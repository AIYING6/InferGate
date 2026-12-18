find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

add_library(infergate_json INTERFACE)
add_library(InferGate::json ALIAS infergate_json)
target_include_directories(infergate_json INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_json INTERFACE NebulaRPC::json)

add_library(infergate_telemetry
    src/telemetry/telemetry.cpp
)
add_library(InferGate::telemetry ALIAS infergate_telemetry)
target_include_directories(infergate_telemetry PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_telemetry PUBLIC InferGate::json Threads::Threads)
target_compile_features(infergate_telemetry PUBLIC cxx_std_20)
infergate_set_warnings(infergate_telemetry)

add_library(infergate_security
    src/security/jwt_hs256.cpp
    src/security/idempotency_store.cpp
)
add_library(InferGate::security ALIAS infergate_security)
target_include_directories(infergate_security PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_security PUBLIC InferGate::json OpenSSL::Crypto)

target_compile_features(infergate_security PUBLIC cxx_std_20)
infergate_set_warnings(infergate_security)

add_library(infergate_redis
    src/redis/redis_client.cpp
    src/redis/distributed_state.cpp
)
add_library(InferGate::redis ALIAS infergate_redis)
target_include_directories(infergate_redis PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_redis PUBLIC InferGate::security NebulaRPC::base)
target_compile_features(infergate_redis PUBLIC cxx_std_20)
infergate_set_warnings(infergate_redis)

add_library(infergate_http
    src/http/http_message.cpp
    src/http/http_parser.cpp
    src/http/http_stream_parser.cpp
    src/http/sse.cpp
)
add_library(InferGate::http ALIAS infergate_http)
target_include_directories(infergate_http PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_http PUBLIC NebulaRPC::net)
target_compile_features(infergate_http PUBLIC cxx_std_20)
infergate_set_warnings(infergate_http)

add_library(infergate_openai
    src/openai/chat_completion.cpp
)
add_library(InferGate::openai ALIAS infergate_openai)
target_include_directories(infergate_openai PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_openai PUBLIC InferGate::json NebulaRPC::base)
target_compile_features(infergate_openai PUBLIC cxx_std_20)
infergate_set_warnings(infergate_openai)


add_library(infergate_scheduler
    src/scheduler/prefix_cache_lru.cpp
    src/scheduler/scheduler_types.cpp
    src/scheduler/scheduler_config.cpp
    src/scheduler/scheduler_wire.cpp
    src/scheduler/backend_registry.cpp
    src/scheduler/scheduler_core.cpp
    src/scheduler/scheduler_server.cpp
    src/scheduler/scheduler_client.cpp
)
add_library(InferGate::scheduler ALIAS infergate_scheduler)
target_include_directories(infergate_scheduler PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_scheduler PUBLIC
    InferGate::json
    NebulaRPC::rpc
    NebulaRPC::net
    Threads::Threads
)
target_compile_features(infergate_scheduler PUBLIC cxx_std_20)
infergate_set_warnings(infergate_scheduler)

add_library(infergate_core
    src/redis/redis_lease_store.cpp
    src/base/blocking_task_executor.cpp
    src/backend/http_backend_client.cpp
    src/backend/backend_connection_pool.cpp
    src/proxy/proxy_config.cpp
    src/proxy/proxy_server.cpp
    src/proxy/proxy_server_stream.cpp
    src/proxy/proxy_server_support.cpp
    src/proxy/request_context.cpp
)
add_library(InferGate::core ALIAS infergate_core)
target_include_directories(infergate_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_core PUBLIC
    InferGate::http
    InferGate::openai
    InferGate::scheduler
    InferGate::security
    InferGate::redis
    InferGate::telemetry
    NebulaRPC::net
    NebulaRPC::rpc
    Threads::Threads
)
target_compile_features(infergate_core PUBLIC cxx_std_20)
infergate_set_warnings(infergate_core)

add_library(infergate_mock_backend
    src/backend/mock_backend_server.cpp
)
add_library(InferGate::mock_backend ALIAS infergate_mock_backend)
target_include_directories(infergate_mock_backend PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_mock_backend PUBLIC
    InferGate::http
    InferGate::openai
    NebulaRPC::net
)
target_compile_features(infergate_mock_backend PUBLIC cxx_std_20)
infergate_set_warnings(infergate_mock_backend)

add_library(infergate_project_marker INTERFACE)
target_link_libraries(infergate_project_marker INTERFACE InferGate::core)

# KV-event adapter library: decodes vLLM's msgspec/msgpack KVEventBatch and
# translates it into the scheduler's forget/remember wire type. No transport
# is baked in -- the CLI below reads length-prefixed batches from stdin so
# the whole path runs without a ZMQ dependency.
add_library(infergate_kv_events
    src/kv_events/msgpack.cpp
    src/kv_events/vllm_events.cpp
    src/kv_events/prefix_translator.cpp
)
add_library(InferGate::kv_events ALIAS infergate_kv_events)
target_include_directories(infergate_kv_events PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(infergate_kv_events PUBLIC InferGate::scheduler)
target_compile_features(infergate_kv_events PUBLIC cxx_std_20)
infergate_set_warnings(infergate_kv_events)

if(NEBULA_BUILD_EXAMPLES)
    add_executable(infergate-proxy apps/infergate_proxy/main.cpp)
    target_link_libraries(infergate-proxy PRIVATE InferGate::core)
    infergate_set_warnings(infergate-proxy)

    add_executable(infer-mock-backend apps/infer_mock_backend/main.cpp)
    target_link_libraries(infer-mock-backend PRIVATE InferGate::mock_backend)
    infergate_set_warnings(infer-mock-backend)

    add_executable(infer-scheduler apps/infer_scheduler/main.cpp)
    target_link_libraries(infer-scheduler PRIVATE InferGate::core)
    infergate_set_warnings(infer-scheduler)

    add_executable(infer-scheduler-aware-demo apps/infer_scheduler_aware_demo/main.cpp)
    target_link_libraries(infer-scheduler-aware-demo PRIVATE InferGate::scheduler)
    infergate_set_warnings(infer-scheduler-aware-demo)

    add_executable(infer-scheduler-benchmark apps/infer_scheduler_benchmark/main.cpp)
    target_link_libraries(infer-scheduler-benchmark PRIVATE InferGate::scheduler)
    infergate_set_warnings(infer-scheduler-benchmark)

    add_executable(infer-kv-event-adapter apps/infer_kv_event_adapter/main.cpp)
    target_link_libraries(infer-kv-event-adapter PRIVATE InferGate::kv_events InferGate::core)
    infergate_set_warnings(infer-kv-event-adapter)

    add_executable(infer-telemetry-demo apps/infer_telemetry_demo/main.cpp)
    target_link_libraries(infer-telemetry-demo PRIVATE InferGate::telemetry)
    infergate_set_warnings(infer-telemetry-demo)

    add_executable(infer-otel-payload-probe apps/infer_otel_payload_probe/main.cpp)
    target_link_libraries(infer-otel-payload-probe PRIVATE InferGate::telemetry)
    infergate_set_warnings(infer-otel-payload-probe)

    add_executable(infer-external-backend-probe apps/infer_external_backend_probe/main.cpp)
    target_link_libraries(infer-external-backend-probe PRIVATE InferGate::core InferGate::json)
    infergate_set_warnings(infer-external-backend-probe)

    add_executable(infer-redis-reality-probe apps/infer_redis_reality_probe/main.cpp)
    target_link_libraries(infer-redis-reality-probe PRIVATE InferGate::redis)
    infergate_set_warnings(infer-redis-reality-probe)
endif()

if(NEBULA_BUILD_TESTS AND BUILD_TESTING)
    # Unit tests. All InferGate tests include "test_support.h" from tests/, so the
    # include dir is added once for the whole block instead of per target.
    # Library keys: http, openai, json, core, scheduler, security, redis,
    #               telemetry, net, threads
    set(INFERGATE_UNIT_TESTS
        "http_parser:http"
        "http_response_parser:http"
        "openai_chat_completion:openai,json"
        "sse_parser:http"
        "http_stream_parser:http"
        "request_context:core,threads"
        "proxy_config:core"
        "scheduler_types:scheduler"
        "prefix_cache_lru:scheduler"
        "scheduler_core:scheduler"
        "scheduler_server_reaper:scheduler,net"
        "scheduler_client_wire:core,net"
        "scheduler_aware_routing:scheduler"
        "kv_events:kv_events"
        "jwt_hs256:security"
        "idempotency_store:security,threads"
        "redis_resp:redis,threads"
        "redis_persistent_connection:redis,threads"
        "blocking_task_executor_exception:core"
        "backend_load_balancer:core"
        "backend_connection_pool:core,threads"
        "telemetry_trace:telemetry"
        "telemetry_pipeline:telemetry"
        "telemetry_otlp_payload:telemetry"
        "redis_distributed_state:redis"
        "redis_lease_store:core,redis"
    )
    foreach(entry IN LISTS INFERGATE_UNIT_TESTS)
        string(REPLACE ":" ";" parts "${entry}")
        list(GET parts 0 test_name)
        list(GET parts 1 lib_keys)
        string(REPLACE "," ";" lib_key_list "${lib_keys}")
        set(libraries)
        foreach(lib_key IN LISTS lib_key_list)
            if(lib_key STREQUAL "http")
                list(APPEND libraries InferGate::http)
            elseif(lib_key STREQUAL "openai")
                list(APPEND libraries InferGate::openai)
            elseif(lib_key STREQUAL "json")
                list(APPEND libraries InferGate::json)
            elseif(lib_key STREQUAL "core")
                list(APPEND libraries InferGate::core)
            elseif(lib_key STREQUAL "scheduler")
                list(APPEND libraries InferGate::scheduler)
            elseif(lib_key STREQUAL "kv_events")
                list(APPEND libraries InferGate::kv_events)
            elseif(lib_key STREQUAL "security")
                list(APPEND libraries InferGate::security)
            elseif(lib_key STREQUAL "redis")
                list(APPEND libraries InferGate::redis)
            elseif(lib_key STREQUAL "telemetry")
                list(APPEND libraries InferGate::telemetry)
            elseif(lib_key STREQUAL "net")
                list(APPEND libraries NebulaRPC::net)
            elseif(lib_key STREQUAL "threads")
                list(APPEND libraries Threads::Threads)
            else()
                message(FATAL_ERROR "Unknown library key '${lib_key}' for test ${test_name}")
            endif()
        endforeach()
        infergate_add_unit_test(infergate_${test_name}_test tests/${test_name}_test.cpp
            LIBRARIES ${libraries} INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    endforeach()

    if(NEBULA_BUILD_EXAMPLES)
        set(IG_MOCK $<TARGET_FILE:infer-mock-backend>)
        set(IG_PROXY $<TARGET_FILE:infergate-proxy>)
        set(IG_SCHED $<TARGET_FILE:infer-scheduler>)
        infergate_add_integration_test(infergate_non_streaming_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_non_streaming_demo.sh 30 ${IG_MOCK} ${IG_PROXY} 19001 18080)
        infergate_add_integration_test(infergate_metrics_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_metrics_test.sh 30 ${IG_MOCK} ${IG_PROXY} 19601 18601)
        infergate_add_integration_test(infergate_multireactor_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_multireactor_test.sh 45 ${IG_MOCK} ${IG_PROXY} 19501 18501)
        infergate_add_integration_test(infergate_backend_timeout_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_backend_timeout_demo.sh 30 ${IG_MOCK} ${IG_PROXY} 19005 18084)
        infergate_add_integration_test(infergate_streaming_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_streaming_demo.sh 30 ${IG_MOCK} ${IG_PROXY} 19002 18081)
        infergate_add_integration_test(infergate_stream_failure_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_stream_failure_demo.sh 30 ${IG_MOCK} ${IG_PROXY} 19003 18082)
        infergate_add_integration_test(infergate_stream_output_limit_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_stream_output_limit_demo.sh 30 ${IG_MOCK} ${IG_PROXY} 19004 18083)
        infergate_add_integration_test(infergate_scheduler_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_scheduler_demo.sh 45 ${IG_MOCK} ${IG_SCHED} ${IG_PROXY} 19011 19012 19100 18091)
        infergate_add_integration_test(infergate_kv_event_adapter_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_kv_event_adapter_test.sh 30 ${IG_SCHED} ${IG_PROXY}
            $<TARGET_FILE:infer-kv-event-adapter> 19200 18100)
        infergate_add_integration_test(infergate_scheduler_idempotency_failure_retry_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_scheduler_idempotency_failure_retry_test.sh 30 ${IG_MOCK} ${IG_SCHED} ${IG_PROXY} 19411 19412 18411)
        infergate_add_integration_test(infergate_auth_idempotency_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_auth_idempotency_demo.sh 30 ${IG_MOCK} ${IG_PROXY} 19201 18201)
        infergate_add_integration_test(infergate_graceful_drain_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_graceful_drain_test.sh 30 ${IG_MOCK} ${IG_PROXY} 19701 18701)
        infergate_add_integration_test(infergate_scheduler_lease_persistence_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_scheduler_lease_persistence_test.sh 45 ${IG_MOCK} ${IG_SCHED} ${IG_PROXY} 19800)
        infergate_add_integration_test(infergate_openai_backend_contract_integration_test
            ${PROJECT_SOURCE_DIR}/scripts/run_infergate_backend_contract_demo.sh 30 ${IG_MOCK} $<TARGET_FILE:infer-external-backend-probe> 19301)

        if(TARGET infer-scheduler-benchmark)
            add_test(NAME infergate_scheduler_benchmark_smoke
                COMMAND infer-scheduler-benchmark 200)
            set_tests_properties(infergate_scheduler_benchmark_smoke PROPERTIES TIMEOUT 120 LABELS benchmark)
        endif()
    endif()
endif()

if(NEBULA_BUILD_FUZZERS)
    add_executable(infergate_json_http_fuzz fuzz/json_http_fuzz.cpp)
    target_link_libraries(infergate_json_http_fuzz PRIVATE InferGate::json InferGate::http)
    target_compile_options(infergate_json_http_fuzz PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(infergate_json_http_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
    infergate_set_warnings(infergate_json_http_fuzz)
endif()
