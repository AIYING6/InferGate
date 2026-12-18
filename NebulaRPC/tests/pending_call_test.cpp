#include <chrono>
#include <cstdlib>
#include <latch>
#include <memory>
#include <thread>

#include "nebula/base/status.h"
#include "nebula/rpc/pending_call.h"
#include "test_support.h"

int main() {
    using nebula::base::Status;
    using nebula::base::StatusCode;
    using nebula::rpc::PendingCall;
    using nebula::rpc::PendingCallTable;
    using nebula::rpc::RpcResponse;

    for (std::uint64_t request_id = 1; request_id <= 500U; ++request_id) {
        PendingCallTable table;
        auto call = std::make_shared<PendingCall>(request_id);
        NEBULA_CHECK(table.insert(call).ok());

        std::latch start_line(3);
        bool response_won = false;
        bool timeout_won = false;

        std::thread response_thread([&] {
            start_line.arrive_and_wait();
            auto taken = table.take(request_id);
            if (taken) {
                RpcResponse response;
                response.payload = "ok";
                response_won = taken->tryComplete(std::move(response));
            }
        });
        std::thread timeout_thread([&] {
            start_line.arrive_and_wait();
            if (table.eraseIfSame(request_id, call)) {
                timeout_won = call->tryComplete(
                    Status(StatusCode::kDeadlineExceeded, "timeout"));
            }
        });
        start_line.arrive_and_wait();
        response_thread.join();
        timeout_thread.join();

        NEBULA_CHECK(response_won != timeout_won);
        NEBULA_CHECK(call->completed());
        NEBULA_CHECK(table.size() == 0U);
        NEBULA_CHECK(call->waitUntil(std::chrono::steady_clock::now()));
    }


    int callback_count = 0;
    bool callback_result_ok = false;
    auto callback_call = std::make_shared<PendingCall>(2001, [&](auto result) {
        ++callback_count;
        callback_result_ok = result.ok();
    });
    RpcResponse callback_response;
    callback_response.payload = "callback";
    NEBULA_CHECK(callback_call->tryComplete(callback_response));
    NEBULA_CHECK(!callback_call->tryComplete(
        Status(StatusCode::kCancelled, "late completion")));
    NEBULA_CHECK(callback_count == 1);
    NEBULA_CHECK(callback_result_ok);

    PendingCallTable fail_table;
    auto first = std::make_shared<PendingCall>(1001);
    auto second = std::make_shared<PendingCall>(1002);
    NEBULA_CHECK(fail_table.insert(first).ok());
    NEBULA_CHECK(fail_table.insert(second).ok());
    fail_table.failAll(Status(StatusCode::kUnavailable, "connection closed"));
    NEBULA_CHECK(fail_table.size() == 0U);
    NEBULA_CHECK(!first->result().ok());
    NEBULA_CHECK(!second->result().ok());
    return EXIT_SUCCESS;
}
