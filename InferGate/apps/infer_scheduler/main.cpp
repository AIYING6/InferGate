#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "infergate/redis/redis_client.h"
#include "infergate/redis/redis_lease_store.h"
#include "infergate/scheduler/scheduler_core.h"
#include "infergate/scheduler/scheduler_server.h"
#include "infergate/scheduler/scheduler_types.h"
#include "nebula/net/event_loop.h"

namespace {

// Self-pipe write end. The signal handler only writes one byte here, which
// is async-signal-safe; every real shutdown step runs on the loop thread.
int g_shutdown_signal_fd = -1;

void onShutdownSignal(int) {
    if (g_shutdown_signal_fd >= 0) {
        const char byte = 's';
        // GCC's warn_unused_result ignores a (void) cast; bind to a local and
        // discard that instead. Nothing can be done on failure from a signal
        // handler anyway.
        const ssize_t written = ::write(g_shutdown_signal_fd, &byte, 1U);
        (void)written;
    }
}

std::uint16_t parsePort(const char* text) {
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || value <= 0 || value > 65535) {
        throw std::invalid_argument("Scheduler port must be between 1 and 65535");
    }
    return static_cast<std::uint16_t>(value);
}

std::chrono::milliseconds parseDrainWindow() {
    // Same env var and default as the proxy so an operator sets one knob
    // for the whole deployment.
    std::chrono::milliseconds window{30000};
    if (const char* text = std::getenv("INFERGATE_DRAIN_SECS")) {
        char* end = nullptr;
        const long seconds = std::strtol(text, &end, 10);
        if (end == text || *end != '\0' || seconds < 0) {
            throw std::invalid_argument("INFERGATE_DRAIN_SECS must be a non-negative integer");
        }
        window = std::chrono::milliseconds(seconds * 1000L);
    }
    return window;
}

std::shared_ptr<infergate::scheduler::LeaseStore> buildLeaseStore(
    const infergate::scheduler::SchedulerConfig& config) {
    if (!config.redis.enabled) {
        return nullptr;  // SchedulerCore falls back to the in-memory store.
    }
    infergate::redis::RedisClientOptions options;
    options.host = config.redis.host;
    options.port = config.redis.port;
    options.password = config.redis.password;
    options.database = config.redis.database;
    auto executor = std::make_shared<infergate::redis::RedisClient>(std::move(options));
    return std::make_shared<infergate::redis::RedisLeaseStore>(
        std::move(executor), config.redis.key_prefix);
}

}  // namespace

int main(int argc, char* argv[]) {
    std::cout.setf(std::ios::unitbuf);
    std::cerr.setf(std::ios::unitbuf);
    try {
        const std::uint16_t port = argc > 1 ? parsePort(argv[1]) : 9100U;
        const std::string config_path =
            argc > 2 ? argv[2] : "config/infergate_backends.json";
        const auto drain_window = parseDrainWindow();

        auto config = infergate::scheduler::loadSchedulerConfig(config_path);
        if (!config.ok()) {
            throw std::runtime_error(config.status().toString());
        }

        auto lease_store = buildLeaseStore(config.value());
        auto core = std::make_shared<infergate::scheduler::SchedulerCore>(
            config.value().lease_ttl, std::string{}, std::move(lease_store));
        auto replace_status = core->replaceBackends(config.value().backends);
        if (!replace_status.ok()) {
            throw std::runtime_error(replace_status.toString());
        }
        // Restore persisted leases before serving any PickEndpoint so the
        // active_leases counters reflect work still running on the backends.
        auto restore_status = core->restoreLeases();
        if (!restore_status.ok()) {
            throw std::runtime_error("Failed to restore leases: " +
                                     restore_status.toString());
        }

        nebula::net::EventLoop loop;
        infergate::scheduler::SchedulerServer server(&loop, port, core);
        server.start();

        int signal_fds[2] = {-1, -1};
        if (pipe(signal_fds) != 0) {
            throw std::runtime_error("Failed to create shutdown self-pipe");
        }
        for (const int fd : signal_fds) {
            const int flags = fcntl(fd, F_GETFL, 0);
            (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        g_shutdown_signal_fd = signal_fds[1];
        struct sigaction action {};
        action.sa_handler = onShutdownSignal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART;
        (void)sigaction(SIGTERM, &action, nullptr);
        (void)sigaction(SIGINT, &action, nullptr);

        std::cout << "InferScheduler listening on 0.0.0.0:" << port
                  << ", config=" << config_path
                  << ", backend_count=" << core->snapshot()->backends.size()
                  << ", lease_ttl_ms=" << config.value().lease_ttl.count()
                  << ", lease_store="
                  << (config.value().redis.enabled ? "redis" : "memory")
                  << ", restored_leases=" << core->activeLeaseCount()
                  << ", drain_secs=" << (drain_window.count() / 1000) << '\n';
        for (const auto& backend : core->snapshot()->backends) {
            std::cout << "BACKEND_REGISTERED id=" << backend.backend_id
                      << " endpoint=" << backend.endpoint()
                      << " capacity=" << backend.capacity
                      << " active_leases=" << backend.active_leases
                      << " lifecycle="
                      << infergate::scheduler::lifecycleStateName(backend.lifecycle)
                      << " health="
                      << infergate::scheduler::healthStateName(backend.health)
                      << " circuit="
                      << infergate::scheduler::circuitStateName(backend.circuit)
                      << '\n';
        }

        // Drain state machine, same shape as the proxy: the listener closes
        // first so proxies reconnect elsewhere, then we wait for in-flight
        // RPC handlers (PickEndpoint etc. are short, but CompleteLease may
        // be mid-write to Redis) to finish or the deadline to expire.
        auto drain_deadline = std::chrono::steady_clock::time_point::max();
        bool draining = false;
        const auto drain_tick = loop.runEvery(std::chrono::milliseconds(100), [&] {
            char buffer[16];
            bool signal_seen = false;
            while (read(signal_fds[0], buffer, sizeof(buffer)) > 0) signal_seen = true;
            if (!signal_seen) {
                if (draining &&
                    (server.activeCallCount() == 0U ||
                     std::chrono::steady_clock::now() >= drain_deadline)) {
                    std::cout << "InferScheduler drain complete: in-flight="
                              << server.activeCallCount() << ", quitting\n";
                    loop.quit();
                }
                return;
            }
            if (!draining) {
                draining = true;
                server.stopAccepting();
                drain_deadline = std::chrono::steady_clock::now() + drain_window;
                std::cout << "InferScheduler entering drain mode: listener closed, in-flight="
                          << server.activeCallCount() << '\n';
                if (drain_window.count() == 0) {
                    loop.quit();
                }
                return;
            }
            // Second SIGTERM/SIGINT = operator wants out now.
            std::cout << "InferScheduler drain interrupted by second signal; quitting\n";
            loop.quit();
        });
        (void)drain_tick;

        loop.loop();

        g_shutdown_signal_fd = -1;
        close(signal_fds[0]);
        close(signal_fds[1]);
    } catch (const std::exception& error) {
        std::cerr << "infer-scheduler failed to start: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
