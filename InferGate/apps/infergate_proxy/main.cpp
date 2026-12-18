#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <unistd.h>

#include "infergate/proxy/proxy_config.h"
#include "infergate/proxy/proxy_server.h"
#include "nebula/net/event_loop.h"

namespace {

volatile sig_atomic_t g_shutdown_signal_fd{-1};

// Async-signal-safe: only write(2) is permitted here. The EventLoop picks the
// byte up on its own thread and performs the real drain handshake there.
void onShutdownSignal(int) {
    if (g_shutdown_signal_fd < 0) return;
    const char token = 's';
    (void)!write(static_cast<int>(g_shutdown_signal_fd), &token, 1U);
}

std::uint16_t parsePort(const char* text, const char* name) {
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || value <= 0 || value > 65535) {
        throw std::invalid_argument(std::string(name) + " must be between 1 and 65535");
    }
    return static_cast<std::uint16_t>(value);
}

std::size_t parseSize(const char* text, const char* name) {
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0' || value == 0U) {
        throw std::invalid_argument(std::string(name) + " must be a positive integer");
    }
    return static_cast<std::size_t>(value);
}

std::size_t parseNonNegativeSize(const char* text, const char* name) {
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') {
        throw std::invalid_argument(std::string(name) + " must be a non-negative integer");
    }
    return static_cast<std::size_t>(value);
}

}  // namespace

int main(int argc, char* argv[]) {
    std::cerr.setf(std::ios::unitbuf);
    try {
        // Layered configuration, lowest precedence first:
        //   1. built-in defaults (ProxyStartupConfig / ProxyOptions)
        //   2. JSON config file (--config path.json), optional
        //   3. positional CLI arguments (kept for backward compatibility)
        //   4. environment variables (highest, so a container can override
        //      a baked-in config file for one deployment)
        infergate::proxy::ProxyStartupConfig startup;
        int positional_base = 1;
        if (argc > 2 && std::string_view(argv[1]) == "--config") {
            auto loaded = infergate::proxy::loadProxyConfig(argv[2]);
            if (!loaded.ok()) {
                throw std::invalid_argument("Failed to load proxy config '" +
                                            std::string(argv[2]) + "': " +
                                            loaded.status().message());
            }
            startup = std::move(loaded.value());
            positional_base = 3;
        }
        const int positional_argc = argc - positional_base + 1;
        auto positional = [&](int index) -> const char* {
            return positional_argc > index ? argv[positional_base + index - 1] : nullptr;
        };
        if (positional_argc > 1) {
            std::cerr << "warning: positional arguments are deprecated; use --config <file.json> "
                         "or INFERGATE_* environment variables instead. Positional values still "
                         "override the config file for backward compatibility.\n";
        }

        std::uint16_t proxy_port = startup.listen_port;
        std::string backend_host = startup.backend_host;
        std::uint16_t backend_port = startup.backend_port;
        if (const char* value = positional(1)) proxy_port = parsePort(value, "Proxy port");
        if (const char* value = positional(2)) backend_host = value;
        if (const char* value = positional(3)) backend_port = parsePort(value, "Backend port");

        infergate::proxy::ProxyOptions options = std::move(startup.options);
        if (const char* access_log = std::getenv("INFERGATE_ACCESS_LOG")) {
            const std::string mode = access_log;
            options.console_access_log =
                mode == "console" || mode == "1" || mode == "on" || mode == "true";
        }
        if (const char* frontend_threads = std::getenv("INFERGATE_FRONTEND_IO_THREADS")) {
            options.frontend_io_threads =
                parseSize(frontend_threads, "Frontend I/O threads");
        }
        if (const char* backend_threads = std::getenv("INFERGATE_BACKEND_IO_THREADS")) {
            options.backend_io_threads =
                parseSize(backend_threads, "Backend I/O threads");
        }
        if (const char* value = positional(4)) {
            options.stream_high_water_mark = parseSize(value, "stream high water mark");
        }
        if (const char* value = positional(5)) {
            options.stream_hard_limit = parseSize(value, "stream hard limit");
        }
        if (const char* value = positional(6)) {
            const std::string mode = value;
            if (mode == "scheduler") {
                options.use_scheduler = true;
            } else if (mode == "direct") {
                options.use_scheduler = false;
            } else {
                throw std::invalid_argument("mode must be direct or scheduler");
            }
        }
        if (const char* value = positional(7)) {
            options.jwt_hs256_secret = value;
            options.require_auth = !options.jwt_hs256_secret.empty() &&
                                   options.jwt_hs256_secret != "-";
        }
        if (const char* value = positional(8)) {
            const std::string redis_mode = value;
            if (redis_mode == "redis") {
                options.use_redis_distributed_state = true;
            } else if (redis_mode == "local") {
                options.use_redis_distributed_state = false;
            } else {
                throw std::invalid_argument("distributed state mode must be local or redis");
            }
        }
        if (const char* value = positional(9)) options.redis_host = value;
        if (const char* value = positional(10)) options.redis_port = parsePort(value, "Redis port");
        if (const char* value = positional(11)) {
            options.distributed_rate_limit_rps = parseNonNegativeSize(value, "Redis distributed RPS");
        }
        if (const char* value = positional(12)) {
            options.backend_request_timeout = std::chrono::milliseconds(
                parseSize(value, "Backend request timeout milliseconds"));
        }
        if (const char* value = positional(13)) {
            options.backend_connections_per_endpoint =
                parseSize(value, "connections per backend");
        }
        if (options.console_access_log) {
            std::cout.setf(std::ios::unitbuf);
        }

        // Graceful drain window. Mirrors sgl-router's --shutdown-drain-secs:
        // after SIGTERM/SIGINT the proxy keeps serving in-flight requests for
        // up to this many seconds (readyz=503, new chat requests=503) before
        // the loop quits. Set to 0 for immediate exit on the first signal.
        std::chrono::milliseconds drain_window = startup.drain_window;
        if (const char* drain_env = std::getenv("INFERGATE_DRAIN_SECS")) {
            drain_window = std::chrono::milliseconds(
                parseNonNegativeSize(drain_env, "Drain seconds") * 1000ULL);
        }

        nebula::net::EventLoop loop;
        infergate::proxy::ProxyServer proxy(
            &loop, proxy_port, backend_host, backend_port, options);
        proxy.start();

        // Self-pipe: the signal handler only writes one byte; the loop thread
        // drains the pipe and runs beginDrain() so nothing non-async-signal-
        // safe ever runs inside the handler.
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

        std::cout << "InferGate Proxy listening on 0.0.0.0:" << proxy_port
                  << (options.use_scheduler ? ", scheduler=" : ", backend=")
                  << backend_host << ':' << backend_port
                  << ", stream_high_water=" << options.stream_high_water_mark
                  << ", stream_hard_limit=" << options.stream_hard_limit
                  << ", backend_timeout_ms=" << options.backend_request_timeout.count()
                  << ", backend_connections=" << options.backend_connections_per_endpoint
                  << ", frontend_io_threads=" << options.frontend_io_threads
                  << ", backend_io_threads=" << options.backend_io_threads
                  << ", mode=" << (options.use_scheduler ? "scheduler" : "direct")
                  << ", auth=" << (options.require_auth ? "jwt-hs256" : "off")
                  << ", idempotency=" << (options.enable_idempotency ? "on" : "off")
                  << ", access_log=" << (options.console_access_log ? "console" : "quiet")
                  << ", drain_secs=" << (drain_window.count() / 1000)
                  << '\n';
        std::cout << "Endpoints: POST /v1/chat/completions (stream=false/true), GET /healthz, GET /readyz, GET /metrics\n";

        // Drain state machine, polled every 100ms on the loop thread.
        //  - idle:    wait for a byte on the self-pipe
        //  - draining: beginDrain() already called; wait until active==0 or deadline
        // A second signal during the drain short-circuits the wait immediately.
        auto drain_deadline = std::chrono::steady_clock::time_point::max();
        const auto drain_tick = loop.runEvery(std::chrono::milliseconds(100), [&] {
            char buffer[16];
            bool signal_seen = false;
            while (read(signal_fds[0], buffer, sizeof(buffer)) > 0) signal_seen = true;
            if (!signal_seen) {
                if (proxy.draining() &&
                    (proxy.activeRequestCount() == 0U ||
                     std::chrono::steady_clock::now() >= drain_deadline)) {
                    std::cout << "InferGate Proxy drain complete: in-flight="
                              << proxy.activeRequestCount() << ", quitting\n";
                    loop.quit();
                }
                return;
            }
            if (!proxy.draining()) {
                proxy.beginDrain();
                drain_deadline = std::chrono::steady_clock::now() + drain_window;
                if (drain_window.count() == 0) {
                    loop.quit();
                    return;
                }
            } else {
                // Second SIGTERM/SIGINT = operator wants out now.
                std::cout << "InferGate Proxy drain interrupted by second signal; quitting\n";
                loop.quit();
            }
        });
        (void)drain_tick;

        loop.loop();
        ::close(signal_fds[0]);
        ::close(signal_fds[1]);
        g_shutdown_signal_fd = -1;
    } catch (const std::exception& error) {
        std::cerr << "infergate-proxy failed to start: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
