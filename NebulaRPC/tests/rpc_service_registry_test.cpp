#include <cstdlib>
#include <string>

#include "nebula/base/status.h"
#include "nebula/rpc/rpc_service_registry.h"
#include "test_support.h"

int main() {
    nebula::rpc::RpcServiceRegistry registry;
    auto status = registry.registerMethod(
        "Demo", "Echo",
        [](std::string_view payload, const nebula::rpc::RpcRequestContext& context)
            -> nebula::base::Result<std::string> {
            return std::to_string(context.request_id) + ":" + std::string(payload);
        });
    NEBULA_CHECK(status.ok());
    NEBULA_CHECK(registry.contains("Demo", "Echo"));
    NEBULA_CHECK(registry.methodCount() == 1U);

    auto duplicate = registry.registerMethod(
        "Demo", "Echo",
        [](std::string_view, const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> { return std::string("duplicate"); });
    NEBULA_CHECK(!duplicate.ok());

    nebula::rpc::RpcRequestContext context;
    context.request_id = 9;
    auto response = registry.invoke("Demo", "Echo", "hello", context);
    NEBULA_CHECK(response.ok());
    NEBULA_CHECK(response.value() == "9:hello");

    auto missing = registry.invoke("Demo", "Missing", "", context);
    NEBULA_CHECK(!missing.ok());
    NEBULA_CHECK(missing.status().code() == nebula::base::StatusCode::kNotFound);

    auto exception_status = registry.registerMethod(
        "Demo", "Throw",
        [](std::string_view, const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> { throw std::runtime_error("boom"); });
    NEBULA_CHECK(exception_status.ok());
    auto exception_result = registry.invoke("Demo", "Throw", "", context);
    NEBULA_CHECK(!exception_result.ok());
    NEBULA_CHECK(exception_result.status().code() == nebula::base::StatusCode::kInternal);
    return EXIT_SUCCESS;
}
