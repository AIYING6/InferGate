find_package(Threads REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_library(nebula_base
    src/base/status.cpp
    src/base/worker_pool.cpp
)

add_library(nebula_json
    src/json/value.cpp
)
add_library(NebulaRPC::json ALIAS nebula_json)
target_include_directories(nebula_json PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(nebula_json PUBLIC NebulaRPC::base)
target_compile_features(nebula_json PUBLIC cxx_std_20)
infergate_set_warnings(nebula_json)
add_library(NebulaRPC::base ALIAS nebula_base)
target_include_directories(nebula_base PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_features(nebula_base PUBLIC cxx_std_20)
infergate_set_warnings(nebula_base)

add_library(nebula_net
    src/net/acceptor.cpp
    src/net/buffer.cpp
    src/net/channel.cpp
    src/net/connector.cpp
    src/net/epoll_poller.cpp
    src/net/event_loop.cpp
    src/net/event_loop_thread.cpp
    src/net/event_loop_thread_pool.cpp
    src/net/inet_address.cpp
    src/net/poller.cpp
    src/net/socket.cpp
    src/net/tcp_client.cpp
    src/net/tcp_connection.cpp
    src/net/tcp_server.cpp
    src/net/timer.cpp
    src/net/timer_queue.cpp
)
add_library(NebulaRPC::net ALIAS nebula_net)
target_include_directories(nebula_net PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(nebula_net PUBLIC NebulaRPC::base Threads::Threads)
target_compile_features(nebula_net PUBLIC cxx_std_20)
infergate_set_warnings(nebula_net)

# C++20 Task 为头文件实现；Target 负责公开 include 与依赖关系。
add_library(nebula_coroutine INTERFACE)
add_library(NebulaRPC::coroutine ALIAS nebula_coroutine)
target_link_libraries(nebula_coroutine INTERFACE NebulaRPC::base NebulaRPC::net)

set(NEBULA_RPC_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(NEBULA_RPC_METADATA_SCHEMA_HEADER
    "${NEBULA_RPC_GENERATED_DIR}/nebula/rpc/rpc_metadata_schema.h"
)
add_custom_command(
    OUTPUT "${NEBULA_RPC_METADATA_SCHEMA_HEADER}"
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_rpc_metadata_schema.py
            --proto ${CMAKE_CURRENT_SOURCE_DIR}/proto/rpc_metadata.proto
            --out "${NEBULA_RPC_METADATA_SCHEMA_HEADER}"
    DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/proto/rpc_metadata.proto
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_rpc_metadata_schema.py
    VERBATIM
)
add_custom_target(nebula_rpc_metadata_schema DEPENDS "${NEBULA_RPC_METADATA_SCHEMA_HEADER}")

add_library(nebula_rpc
    ${NEBULA_RPC_METADATA_SCHEMA_HEADER}
    src/rpc/admin_server.cpp
    src/rpc/connection_pool.cpp
    src/rpc/metadata_codec.cpp
    src/rpc/pending_call.cpp
    src/rpc/rpc_channel.cpp
    src/rpc/rpc_codec.cpp
    src/rpc/rpc_server.cpp
    src/rpc/rpc_service_registry.cpp
    src/rpc/service_discovery.cpp
    src/rpc/wire_protocol.cpp
)
add_library(NebulaRPC::rpc ALIAS nebula_rpc)
add_dependencies(nebula_rpc nebula_rpc_metadata_schema)
target_include_directories(nebula_rpc PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${NEBULA_RPC_GENERATED_DIR}>
)
target_link_libraries(nebula_rpc PUBLIC NebulaRPC::base NebulaRPC::json NebulaRPC::net NebulaRPC::coroutine)
target_compile_features(nebula_rpc PUBLIC cxx_std_20)
infergate_set_warnings(nebula_rpc)

if(NEBULA_BUILD_EXAMPLES)
    add_executable(nebula_echo_server examples/echo_server.cpp)
    target_link_libraries(nebula_echo_server PRIVATE NebulaRPC::net)
    infergate_set_warnings(nebula_echo_server)

    add_executable(nebula_echo_client examples/echo_client.cpp)
    target_link_libraries(nebula_echo_client PRIVATE NebulaRPC::base Threads::Threads)
    infergate_set_warnings(nebula_echo_client)

    add_executable(nebula_rpc_codec_demo examples/rpc_codec_demo.cpp)
    target_link_libraries(nebula_rpc_codec_demo PRIVATE NebulaRPC::rpc)
    infergate_set_warnings(nebula_rpc_codec_demo)

    add_executable(nebula_rpc_frame_echo_server examples/rpc_frame_echo_server.cpp)
    target_link_libraries(nebula_rpc_frame_echo_server PRIVATE NebulaRPC::rpc NebulaRPC::net)
    infergate_set_warnings(nebula_rpc_frame_echo_server)

    add_executable(nebula_rpc_frame_echo_client examples/rpc_frame_echo_client.cpp)
    target_link_libraries(nebula_rpc_frame_echo_client PRIVATE NebulaRPC::rpc Threads::Threads)
    infergate_set_warnings(nebula_rpc_frame_echo_client)

    add_executable(nebula_rpc_server examples/rpc_server.cpp)
    target_link_libraries(nebula_rpc_server PRIVATE NebulaRPC::rpc NebulaRPC::net)
    infergate_set_warnings(nebula_rpc_server)

    add_executable(nebula_rpc_client examples/rpc_client.cpp)
    target_link_libraries(nebula_rpc_client PRIVATE NebulaRPC::rpc NebulaRPC::net Threads::Threads)
    infergate_set_warnings(nebula_rpc_client)

    add_executable(nebula_rpc_async_server examples/rpc_async_server.cpp)
    target_link_libraries(nebula_rpc_async_server PRIVATE NebulaRPC::rpc NebulaRPC::net)
    infergate_set_warnings(nebula_rpc_async_server)

    add_executable(nebula_rpc_async_client examples/rpc_async_client.cpp)
    target_link_libraries(nebula_rpc_async_client PRIVATE NebulaRPC::rpc NebulaRPC::net Threads::Threads)
    infergate_set_warnings(nebula_rpc_async_client)

    add_executable(nebula_rpc_pool_client examples/rpc_pool_client.cpp)
    target_link_libraries(nebula_rpc_pool_client PRIVATE NebulaRPC::rpc NebulaRPC::net Threads::Threads)
    infergate_set_warnings(nebula_rpc_pool_client)

    add_executable(nebula_rpc_reconnect_client examples/rpc_reconnect_client.cpp)
    target_link_libraries(nebula_rpc_reconnect_client PRIVATE NebulaRPC::rpc NebulaRPC::net Threads::Threads)
    infergate_set_warnings(nebula_rpc_reconnect_client)
endif()

if(NEBULA_BUILD_TESTS AND BUILD_TESTING)
    # Unit tests: one line each. Link libraries are chosen per test because the
    # suites deliberately depend on different layers (base / net / rpc / coroutine).
    set(NEBULA_UNIT_TESTS
        "status:base"
        "buffer:net"
        "event_loop:net"
        "rpc_codec:rpc"
        "rpc_codec_stream:rpc"
        "rpc_codec_error:rpc"
        "metadata_codec:rpc"
        "rpc_service_registry:rpc"
        "pending_call:rpc,threads"
        "cancellation:base,threads"
        "worker_pool:base,threads"
        "task:coroutine,threads"
        "service_discovery:rpc,threads"
        "latency_histogram:rpc"
        "connection_pool:rpc,net,threads"
        "graceful_shutdown:rpc,net,threads"
        "retry_throttle:rpc,net,threads"
        "server_observability:rpc,net,threads"
        "server_protection:rpc,net,threads"
    )
    foreach(entry IN LISTS NEBULA_UNIT_TESTS)
        string(REPLACE ":" ";" parts "${entry}")
        list(GET parts 0 test_name)
        list(GET parts 1 lib_keys)
        string(REPLACE "," ";" lib_key_list "${lib_keys}")
        set(libraries)
        foreach(lib_key IN LISTS lib_key_list)
            if(lib_key STREQUAL "base")
                list(APPEND libraries NebulaRPC::base)
            elseif(lib_key STREQUAL "net")
                list(APPEND libraries NebulaRPC::net)
            elseif(lib_key STREQUAL "rpc")
                list(APPEND libraries NebulaRPC::rpc)
            elseif(lib_key STREQUAL "coroutine")
                list(APPEND libraries NebulaRPC::coroutine)
            elseif(lib_key STREQUAL "threads")
                list(APPEND libraries Threads::Threads)
            else()
                message(FATAL_ERROR "Unknown library key '${lib_key}' for test ${test_name}")
            endif()
        endforeach()
        infergate_add_unit_test(nebula_${test_name}_test tests/${test_name}_test.cpp
            LIBRARIES ${libraries})
    endforeach()

    # In-process RPC integration: a real RpcServer + RpcChannel over 127.0.0.1
    # asserting terminal states and callback counts under timeout / cancel /
    # disconnect / reconnect / multiplexing.
    infergate_add_unit_test(nebula_rpc_integration_test tests/rpc_integration_test.cpp
        LIBRARIES NebulaRPC::rpc NebulaRPC::net Threads::Threads
        TIMEOUT 60 LABELS integration)

    if(NEBULA_BUILD_EXAMPLES)
        infergate_add_integration_test(nebula_echo_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_echo_demo.sh 10
            $<TARGET_FILE:nebula_echo_server> $<TARGET_FILE:nebula_echo_client> 18889 "integration-message")
        infergate_add_integration_test(nebula_rpc_frame_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_rpc_frame_demo.sh 10
            $<TARGET_FILE:nebula_rpc_frame_echo_server> $<TARGET_FILE:nebula_rpc_frame_echo_client> 18891)
        infergate_add_integration_test(nebula_rpc_call_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_rpc_call_demo.sh 20
            $<TARGET_FILE:nebula_rpc_server> $<TARGET_FILE:nebula_rpc_client> 18893)
        infergate_add_integration_test(nebula_rpc_async_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_rpc_async_demo.sh 20
            $<TARGET_FILE:nebula_rpc_async_server> $<TARGET_FILE:nebula_rpc_async_client> 18895)
        infergate_add_integration_test(nebula_rpc_pool_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_rpc_pool_demo.sh 25
            $<TARGET_FILE:nebula_rpc_server> $<TARGET_FILE:nebula_rpc_pool_client> 18897
            ${PROJECT_SOURCE_DIR}/config/services.json)
        infergate_add_integration_test(nebula_rpc_reconnect_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_rpc_reconnect_demo.sh 25
            $<TARGET_FILE:nebula_rpc_server> $<TARGET_FILE:nebula_rpc_reconnect_client> 18899)
    endif()
endif()

if(NEBULA_BUILD_BENCHMARKS)
    add_executable(nebula_loop_bench benchmarks/loop_scalability_bench.cpp)
    target_link_libraries(nebula_loop_bench PRIVATE NebulaRPC::rpc NebulaRPC::net)
    infergate_set_warnings(nebula_loop_bench)

    add_executable(nebula_pool_bench benchmarks/pool_retry_bench.cpp)
    target_link_libraries(nebula_pool_bench PRIVATE NebulaRPC::rpc NebulaRPC::net Threads::Threads)
    infergate_set_warnings(nebula_pool_bench)

    add_executable(nebula_soak benchmarks/soak.cpp)
    target_link_libraries(nebula_soak PRIVATE NebulaRPC::rpc NebulaRPC::net Threads::Threads)
    infergate_set_warnings(nebula_soak)
endif()

if(NEBULA_BUILD_FUZZERS)
    add_executable(nebula_rpc_codec_fuzz fuzz/rpc_codec_fuzz.cpp)
    target_link_libraries(nebula_rpc_codec_fuzz PRIVATE NebulaRPC::rpc)
    target_compile_options(nebula_rpc_codec_fuzz PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(nebula_rpc_codec_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
    infergate_set_warnings(nebula_rpc_codec_fuzz)
endif()
