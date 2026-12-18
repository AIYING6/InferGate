#include <cstdlib>
#include <string>

#include "nebula/base/result.h"
#include "nebula/base/status.h"
#include "test_support.h"

int main() {
    using nebula::base::Result;
    using nebula::base::Status;
    using nebula::base::StatusCode;

    const Status ok;
    NEBULA_CHECK(ok.ok());
    NEBULA_CHECK(ok.toString() == "OK");

    const Status invalid(StatusCode::kInvalidArgument, "端口错误");
    NEBULA_CHECK(!invalid.ok());
    NEBULA_CHECK(invalid.toString() == "INVALID_ARGUMENT: 端口错误");

    Result<int> value_result(42);
    NEBULA_CHECK(value_result.ok());
    NEBULA_CHECK(value_result.value() == 42);

    Result<int> error_result(Status(StatusCode::kUnavailable, "服务不可用"));
    NEBULA_CHECK(!error_result.ok());
    NEBULA_CHECK(error_result.status().code() == StatusCode::kUnavailable);

    return EXIT_SUCCESS;
}
