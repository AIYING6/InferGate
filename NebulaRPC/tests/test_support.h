#pragma once

// Backward-compatible NebulaRPC test support. New tests should prefer the
// INFERT_EXPECT_* / INFERT_TEST_CASE macros from the shared header:
// they print expected vs. actual values and keep running after a failure.

#include "test_assertions.h"

#define NEBULA_CHECK(condition)                                                            \
    do {                                                                                   \
        if (!(condition)) {                                                                \
            std::cerr << "Check failed: " #condition << " at " << __FILE__ << ':' << __LINE__ \
                      << '\n';                                                             \
            return EXIT_FAILURE;                                                           \
        }                                                                                  \
    } while (false)
