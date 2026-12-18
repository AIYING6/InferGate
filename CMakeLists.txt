cmake_minimum_required(VERSION 3.28)

project(
    InferGate
    VERSION 1.9.0
    DESCRIPTION "C++20 OpenAI-compatible LLM inference gateway on the NebulaRPC runtime"
    LANGUAGES CXX
)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This project depends on epoll/eventfd/timerfd and supports Linux only. Windows users should build under WSL2.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

option(NEBULA_BUILD_EXAMPLES "Build NebulaRPC examples" ON)
option(NEBULA_BUILD_TESTS "Build NebulaRPC tests" ON)
option(NEBULA_BUILD_BENCHMARKS "Build NebulaRPC benchmarks and soak" ON)
option(NEBULA_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(NEBULA_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(NEBULA_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(NEBULA_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(NEBULA_BUILD_FUZZERS "Build libFuzzer parser/codec targets (Clang only)" OFF)
option(NEBULA_ENABLE_COVERAGE "Enable Clang source-based coverage instrumentation" OFF)


if(NEBULA_BUILD_FUZZERS AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "NEBULA_BUILD_FUZZERS currently requires Clang/libFuzzer.")
endif()

if(NEBULA_ENABLE_COVERAGE)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "NEBULA_ENABLE_COVERAGE currently requires Clang/llvm-profdata/llvm-cov.")
    endif()
    add_compile_options(-fprofile-instr-generate -fcoverage-mapping)
    add_link_options(-fprofile-instr-generate -fcoverage-mapping)
endif()

if(NEBULA_ENABLE_ASAN AND NEBULA_ENABLE_TSAN)
    message(FATAL_ERROR "ASan and TSan cannot be enabled in the same build.")
endif()

if(NEBULA_ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()

if(NEBULA_ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

if(NEBULA_ENABLE_UBSAN)
    add_compile_options(-fsanitize=undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=undefined)
endif()

include(CTest)

# ---------------------------------------------------------------------------
# Shared helper functions for both sub-projects.
# ---------------------------------------------------------------------------

# Production-grade warning set shared by libraries, apps and tests.
function(infergate_set_warnings target)
    target_compile_options(${target} PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wshadow
        -Wnon-virtual-dtor
    )
    if(NEBULA_WARNINGS_AS_ERRORS)
        target_compile_options(${target} PRIVATE -Werror)
    endif()
endfunction()

# infergate_add_unit_test(<name> <source>
#                         [LIBRARIES <lib>...]
#                         [INCLUDE_DIRS <dir>...]
#                         [TIMEOUT <seconds>]
#                         [LABELS <label>...])
#
# Builds `<name>` from `<source>`, applies the shared warning set, links the
# given libraries and registers it with CTest. Using a single function keeps
# per-test boilerplate to one line and guarantees every test gets the same
# flags, instead of the previous copy-pasted 5-line blocks per test.
function(infergate_add_unit_test name source)
    cmake_parse_arguments(INFERGATE_TEST "" "TIMEOUT" "LIBRARIES;INCLUDE_DIRS;LABELS" ${ARGN})

    add_executable(${name} ${source})
    # Shared assertion header (tests/test_assertions.h) is always visible.
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/tests)
    if(INFERGATE_TEST_LIBRARIES)
        target_link_libraries(${name} PRIVATE ${INFERGATE_TEST_LIBRARIES})
    endif()
    if(INFERGATE_TEST_INCLUDE_DIRS)
        target_include_directories(${name} PRIVATE ${INFERGATE_TEST_INCLUDE_DIRS})
    endif()
    infergate_set_warnings(${name})
    add_test(NAME ${name} COMMAND ${name})
    if(INFERGATE_TEST_TIMEOUT)
        set_tests_properties(${name} PROPERTIES TIMEOUT ${INFERGATE_TEST_TIMEOUT})
    endif()
    if(INFERGATE_TEST_LABELS)
        set_tests_properties(${name} PROPERTIES LABELS ${INFERGATE_TEST_LABELS})
    endif()
endfunction()

# infergate_add_integration_test(<name> <script> <timeout> [args...])
#
# Registers a bash-driven integration test. The script is expected to start its
# own processes, drive the scenario and exit non-zero on failure.
function(infergate_add_integration_test name script timeout)
    add_test(
        NAME ${name}
        COMMAND bash ${script} ${ARGN}
    )
    set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout} LABELS integration)
endfunction()

add_subdirectory(NebulaRPC)
add_subdirectory(InferGate)
