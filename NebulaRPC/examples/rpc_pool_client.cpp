#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "nebula/base/status.h"
#include "nebula/net/event_loop_thread.h"
#include "nebula/rpc/connection_pool.h"
#include "nebula/rpc/service_discovery.h"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const std::filesystem::path config_path =
            argc >= 2 ? argv[1] : "config/services.json";

        nebula::rpc::JsonServiceDiscovery discovery(config_path);
        const auto load_status = discovery.loadOnce();
        require(load_status.ok(), load_status.toString());
        const auto snapshot = discovery.snapshot();
        require(snapshot != nullptr, "服务发现 Snapshot 为空");
        const auto* endpoints = snapshot->find("DemoService");
        require(endpoints != nullptr && !endpoints->empty(),
                "DemoService 没有 Endpoint");

        nebula::net::EventLoopThread io_thread({}, "rpc-pool-client-io");
        auto* io_loop = io_thread.startLoop();
        auto pool_result = nebula::rpc::RpcConnectionPool::create(
            io_loop, endpoints->front(), "DemoServicePool");
        require(pool_result.ok(), pool_result.status().toString());
        auto pool = std::move(pool_result).value();
        require(pool->start().ok(), "连接池启动失败");
        require(pool->waitUntilReady(),
                "连接池最小连接数未在 2 秒内就绪");

        auto echo = pool->call("DemoService", "Echo", "pool-ready",
                               std::chrono::seconds(1));
        require(echo.ok(), "连接池 Echo 失败: " + echo.status().toString());
        require(echo.value().payload == "echo:pool-ready", "Echo 返回内容错误");
        std::cout << "连接池普通调用成功: " << echo.value().payload << '\n';

        constexpr int kParallelSlowCalls = 3;

        // 第一波并发只负责触发 max_connections=3 的扩容。连接建立是异步的，
        // 不把“第三条 TCP 连接必须在前两次 150ms SlowEcho 返回前就完成”当成功条件，
        // 否则测试会把调度时机误当成连接池功能语义。
        std::atomic_int warmup_success_count{0};
        std::barrier warmup_gate(kParallelSlowCalls + 1);
        std::vector<std::thread> warmup_callers;
        warmup_callers.reserve(kParallelSlowCalls);
        for (int index = 0; index < kParallelSlowCalls; ++index) {
            warmup_callers.emplace_back([pool, index, &warmup_success_count,
                                         &warmup_gate] {
                warmup_gate.arrive_and_wait();
                auto response = pool->call(
                    "DemoService", "SlowEcho", "warmup-" + std::to_string(index),
                    std::chrono::seconds(2));
                if (response.ok() && response.value().payload ==
                                         "slow:warmup-" + std::to_string(index)) {
                    warmup_success_count.fetch_add(1);
                }
            });
        }
        warmup_gate.arrive_and_wait();
        for (auto& caller : warmup_callers) {
            caller.join();
        }
        require(warmup_success_count.load() == kParallelSlowCalls,
                "扩容触发阶段 SlowEcho 没有全部成功");

        bool three_connections_ready = false;
        for (int attempt = 0; attempt < 100; ++attempt) {
            const auto current = pool->stats();
            if (current.connection_count == 3U && current.connected_count == 3U) {
                three_connections_ready = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(three_connections_ready,
                "触发扩容后第三条连接未在等待窗口内就绪");

        // 第二波在三条连接都 Ready 之后同时起跑，专门验证 Least-In-Flight 能把
        // 三个并发请求各分配到一个空闲连接。这样把“扩容建立连接”和“负载分配”
        // 两个机制拆开验证，避免依赖机器调度速度。
        std::atomic_int success_count{0};
        std::barrier load_gate(kParallelSlowCalls + 1);
        std::vector<std::thread> callers;
        callers.reserve(kParallelSlowCalls);
        for (int index = 0; index < kParallelSlowCalls; ++index) {
            callers.emplace_back([pool, index, &success_count, &load_gate] {
                load_gate.arrive_and_wait();
                auto response = pool->call(
                    "DemoService", "SlowEcho", "slow-" + std::to_string(index),
                    std::chrono::seconds(2));
                if (response.ok() &&
                    response.value().payload == "slow:slow-" + std::to_string(index)) {
                    success_count.fetch_add(1);
                }
            });
        }
        load_gate.arrive_and_wait();

        bool saw_three_busy_connections = false;
        for (int attempt = 0; attempt < 100; ++attempt) {
            const auto current = pool->stats();
            if (current.connection_count == 3U && current.connected_count == 3U &&
                current.total_in_flight == 3U) {
                saw_three_busy_connections = true;
                std::cout << "Least-In-Flight 三连接负载: ";
                for (const auto& slot : current.slots) {
                    std::cout << "conn" << slot.index << '=' << slot.in_flight << ' ';
                }
                std::cout << '\n';
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (auto& caller : callers) {
            caller.join();
        }
        require(success_count.load() == kParallelSlowCalls,
                "并发 SlowEcho 没有全部成功");
        require(saw_three_busy_connections,
                "三连接 Ready 后仍未观察到各承载一个 In-flight 请求");

        // 单连接、单 In-flight、一个等待位置：第三个请求必须被快速拒绝。
        auto bounded_endpoint = endpoints->front();
        bounded_endpoint.id = "bounded-demo";
        bounded_endpoint.min_connections = 1;
        bounded_endpoint.max_connections = 1;
        bounded_endpoint.max_inflight_per_connection = 1;
        bounded_endpoint.max_waiting_requests = 1;
        auto bounded_result = nebula::rpc::RpcConnectionPool::create(
            io_loop, bounded_endpoint, "BoundedPool");
        require(bounded_result.ok(), bounded_result.status().toString());
        auto bounded_pool = std::move(bounded_result).value();
        require(bounded_pool->start().ok(), "有界连接池启动失败");
        require(bounded_pool->waitUntilReady(),
                "有界连接池未就绪");

        std::thread first([bounded_pool] {
            (void)bounded_pool->call("DemoService", "SlowEcho", "first",
                                     std::chrono::seconds(2));
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::thread second([bounded_pool] {
            (void)bounded_pool->call("DemoService", "SlowEcho", "second",
                                     std::chrono::seconds(2));
        });

        bool waiter_registered = false;
        for (int attempt = 0; attempt < 30; ++attempt) {
            if (bounded_pool->stats().waiting_requests == 1U) {
                waiter_registered = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        require(waiter_registered, "第二个请求没有进入有界等待队列");

        auto overflow = bounded_pool->call("DemoService", "Echo", "overflow",
                                           std::chrono::seconds(1));
        require(!overflow.ok(), "等待队列已满时第三个请求不应成功");
        require(overflow.status().code() ==
                    nebula::base::StatusCode::kResourceExhausted,
                "等待队列已满应返回 RESOURCE_EXHAUSTED");
        std::cout << "有界等待队列拒绝成功: " << overflow.status().toString() << '\n';

        first.join();
        second.join();
        bounded_pool->stop();
        bounded_pool.reset();
        pool->stop();
        pool.reset();

        std::cout << "NebulaRPC 连接池与服务发现集成演示成功。" << std::endl;
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "连接池客户端运行失败: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
