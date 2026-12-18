#pragma once

// Shared assertion layer for all unit tests.
//
// Design goals:
//   * Zero external dependency (no doctest/gtest download), header-only.
//   * Print expected vs. actual values instead of only the expression text.
//   * Keep running after a failed check so one run exposes as many problems as
//     possible; the test binary still exits non-zero through INFERT_TEST_MAIN.
//   * Provide a TEST_CASE registry so a multi-scenario file reads as a list of
//     named cases rather than one long main().
//
// Sub-project headers keep their legacy `<PROJECT>_CHECK` macros (which still
// early-return) for backward compatibility with existing tests.

#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace infert::test {

struct Registry {
    struct Entry {
        const char* name;
        std::function<bool()> body;
    };
    std::vector<Entry> cases;
    std::size_t failed_checks{0};
    std::size_t passed_checks{0};
    bool abort_current{false};
};

// Inline variable => one instance per binary even if the header is included
// from several translation units.
inline Registry& registry() {
    static Registry instance;
    return instance;
}

inline void record_failure(const char* file, int line, std::string_view what) {
    ++registry().failed_checks;
    std::cerr << "  [FAIL] " << file << ':' << line << "  " << what << '\n';
}

inline void record_success() { ++registry().passed_checks; }

// Fallback for types without operator<<: print "<unprintable>".
template <class T, class = void>
struct IsStreamable : std::false_type {};
template <class T>
struct IsStreamable<T, std::void_t<decltype(std::declval<std::ostream&>()
                                                << std::declval<const T&>())>>
    : std::true_type {};

template <class T>
std::string stringify(const T& value) {
    if constexpr (IsStreamable<T>::value) {
        std::ostringstream out;
        out << value;
        return out.str();
    } else {
        return "<unprintable>";
    }
}

inline std::string stringify(std::string_view value) {
    return '"' + std::string(value) + '"';
}
inline std::string stringify(const char* value) {
    return value ? '"' + std::string(value) + '"' : "nullptr";
}
inline std::string stringify(bool value) { return value ? "true" : "false"; }

}  // namespace infert::test

// ---------------------------------------------------------------------------
// Public macros
// ---------------------------------------------------------------------------

// Equality with value printing: INFERT_EXPECT_EQ(a.StatusCode(), StatusCode::kOk)
#define INFERT_EXPECT_EQ(actual, expected)                                              \
    do {                                                                                   \
        const auto& infert_actual_ = (actual);                                          \
        const auto& infert_expected_ = (expected);                                      \
        if (infert_actual_ == infert_expected_) {                                    \
            ::infert::test::record_success();                                           \
        } else {                                                                           \
            std::ostringstream infert_what_;                                            \
            infert_what_ << "EXPECT_EQ failed\n"                                        \
                            << "    expected: "                                            \
                            << ::infert::test::stringify(infert_expected_) << '\n'   \
                            << "    actual:   "                                            \
                            << ::infert::test::stringify(infert_actual_) << '\n'     \
                            << "    expr:     " #actual " == " #expected;                  \
            ::infert::test::record_failure(__FILE__, __LINE__, infert_what_.str());  \
        }                                                                                  \
    } while (false)

#define INFERT_EXPECT_NE(actual, unexpected)                                            \
    do {                                                                                   \
        const auto& infert_actual_ = (actual);                                          \
        const auto& infert_unexpected_ = (unexpected);                                  \
        if (!(infert_actual_ == infert_unexpected_)) {                               \
            ::infert::test::record_success();                                           \
        } else {                                                                           \
            std::ostringstream infert_what_;                                            \
            infert_what_ << "EXPECT_NE failed\n"                                        \
                            << "    both are: "                                            \
                            << ::infert::test::stringify(infert_actual_) << '\n'     \
                            << "    expr:      " #actual " != " #unexpected;               \
            ::infert::test::record_failure(__FILE__, __LINE__, infert_what_.str());  \
        }                                                                                  \
    } while (false)

#define INFERT_EXPECT_TRUE(expr)                                                       \
    do {                                                                                   \
        if ((expr)) {                                                                      \
            ::infert::test::record_success();                                           \
        } else {                                                                           \
            ::infert::test::record_failure(__FILE__, __LINE__,                          \
                                             "EXPECT_TRUE failed: " #expr);               \
        }                                                                                  \
    } while (false)

#define INFERT_EXPECT_FALSE(expr)                                                      \
    do {                                                                                   \
        if (!(expr)) {                                                                     \
            ::infert::test::record_success();                                           \
        } else {                                                                           \
            ::infert::test::record_failure(__FILE__, __LINE__,                          \
                                             "EXPECT_FALSE failed: " #expr);              \
        }                                                                                  \
    } while (false)

#define INFERT_EXPECT_LT(a, b)                                                         \
    do {                                                                                   \
        const auto& infert_a_ = (a);                                                   \
        const auto& infert_b_ = (b);                                                   \
        if (infert_a_ < infert_b_) {                                                 \
            ::infert::test::record_success();                                           \
        } else {                                                                           \
            std::ostringstream infert_what_;                                            \
            infert_what_ << "EXPECT_LT failed\n"                                        \
                            << "    expected: " #a " < " #b "\n"                           \
                            << "    actual:   "                                            \
                            << ::infert::test::stringify(infert_a_) << " vs "        \
                            << ::infert::test::stringify(infert_b_);                 \
            ::infert::test::record_failure(__FILE__, __LINE__, infert_what_.str());  \
        }                                                                                  \
    } while (false)

#define INFERT_EXPECT_THROW(expr, ExceptionType)                                       \
    do {                                                                                   \
        bool infert_threw_ = false;                                                     \
        try {                                                                              \
            (void)(expr);                                                                  \
        } catch (const ExceptionType&) {                                                   \
            infert_threw_ = true;                                                       \
        } catch (...) {                                                                    \
            ::infert::test::record_failure(                                             \
                __FILE__, __LINE__,                                                        \
                "EXPECT_THROW failed: " #expr " threw a different exception type");        \
            break;                                                                         \
        }                                                                                  \
        if (infert_threw_) {                                                            \
            ::infert::test::record_success();                                           \
        } else {                                                                           \
            ::infert::test::record_failure(                                             \
                __FILE__, __LINE__, "EXPECT_THROW failed: " #expr " did not throw");       \
        }                                                                                  \
    } while (false)

// Register a named case. Usage:
//   INFERT_TEST_CASE("deadline produces DEADLINE_EXCEEDED") { ... }
// Three-level indirection: __LINE__ is expanded when it flows through the
// middle macro, *before* the innermost macro pastes it into an identifier.
// With only two levels GCC keeps `line` as the literal token __LINE__ inside
// the ## operand, so every case collides on infert_case___LINE__.
#define INFERT_TEST_CASE_IMPL(name, line)                                               \
    static void infert_case_##line();                                                   \
    static const bool infert_registered_##line =                                        \
        (::infert::test::registry().cases.push_back(                                    \
             {name, [] { infert_case_##line(); return true; }}),                        \
         true);                                                                            \
    static void infert_case_##line()

#define INFERT_TEST_CASE_I(name, line) INFERT_TEST_CASE_IMPL(name, line)
#define INFERT_TEST_CASE(name) INFERT_TEST_CASE_I(name, __LINE__)

// Define main() for a test binary built from TEST_CASE registrations.
#define INFERT_TEST_MAIN()                                                              \
    int main() {                                                                           \
        std::size_t failed_cases = 0U;                                                     \
        for (const auto& entry : ::infert::test::registry().cases) {                    \
            const auto before = ::infert::test::registry().failed_checks;               \
            std::cout << "[ RUN      ] " << entry.name << '\n';                            \
            try {                                                                          \
                entry.body();                                                              \
            } catch (const std::exception& error) {                                        \
                ++::infert::test::registry().failed_checks;                             \
                std::cerr << "  [EXCEPTION] " << error.what() << '\n';                     \
            } catch (...) {                                                                \
                ++::infert::test::registry().failed_checks;                             \
                std::cerr << "  [EXCEPTION] unknown exception\n";                           \
            }                                                                              \
            if (::infert::test::registry().failed_checks != before) {                   \
                ++failed_cases;                                                            \
                std::cout << "[     FAIL ] " << entry.name << '\n';                        \
            } else {                                                                       \
                std::cout << "[       OK ] " << entry.name << '\n';                        \
            }                                                                              \
        }                                                                                  \
        const auto& reg = ::infert::test::registry();                                   \
        std::cout << (reg.cases.size() - failed_cases) << '/' << reg.cases.size()           \
                  << " cases passed, " << reg.passed_checks << " checks passed, "           \
                  << reg.failed_checks << " failed\n";                                     \
        return (failed_cases == 0U && reg.failed_checks == 0U) ? EXIT_SUCCESS : EXIT_FAILURE; \
    }

// Backward-compatible early-return check (same semantics as the legacy macros).
#define INFERT_CHECK(condition)                                                         \
    do {                                                                                   \
        if (!(condition)) {                                                                \
            std::cerr << "CHECK failed: " #condition << " at " << __FILE__ << ':'          \
                      << __LINE__ << '\n';                                                 \
            return EXIT_FAILURE;                                                           \
        }                                                                                  \
    } while (false)
