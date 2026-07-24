cmake_minimum_required(VERSION 3.16)
project(cocoserve VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Protobuf REQUIRED)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

find_path(ASIO_INCLUDE_DIR asio.hpp REQUIRED)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
add_subdirectory(third_party/googletest EXCLUDE_FROM_ALL)

set(PROTO_FILE "${PROJECT_SOURCE_DIR}/proto/message.proto")
set(PROTO_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/proto")
set(PROTO_SRCS "${PROTO_GENERATED_DIR}/message.pb.cc")
set(PROTO_HDRS "${PROTO_GENERATED_DIR}/message.pb.h")

add_custom_command(
    OUTPUT ${PROTO_SRCS} ${PROTO_HDRS}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PROTO_GENERATED_DIR}"
    COMMAND "${Protobuf_PROTOC_EXECUTABLE}"
            --cpp_out=${CMAKE_CURRENT_BINARY_DIR}
            --proto_path=${PROJECT_SOURCE_DIR}
            "${PROTO_FILE}"
    DEPENDS "${PROTO_FILE}"
    COMMENT "Generating C++ sources from proto/message.proto"
    VERBATIM
)

set(NETWORK_SRCS    src/network/connection.cc)
set(CONTROLLER_SRCS
    src/controller/profiler.cc
    src/controller/task_queue.cc
    src/controller/worker_registry.cc
    src/controller/clockwork_scheduler.cc
    src/controller/scheduler.cc
    src/controller/proteus_scheduler.cc
    src/controller/shepherd_scheduler.cc
    src/controller/cocoserve_scheduler.cc
)
set(APPS_SRCS
    src/apps/server_app.cc
    src/apps/worker_app.cc
    src/apps/client_app.cc
)

add_library(cocoserve_lib STATIC
    ${PROTO_SRCS}
    ${NETWORK_SRCS}
    ${CONTROLLER_SRCS}
    ${APPS_SRCS}
)

# Compatibility shim for the bundled HiGHS static library.
add_library(highs_compat STATIC src/controller/highs_compat.cc)

target_compile_definitions(cocoserve_lib PUBLIC ASIO_STANDALONE)
target_include_directories(cocoserve_lib
    PUBLIC
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}
        ${CMAKE_CURRENT_BINARY_DIR}
)
target_include_directories(cocoserve_lib SYSTEM
    PUBLIC
        ${Protobuf_INCLUDE_DIRS}
        ${ASIO_INCLUDE_DIR}
        ${PROJECT_SOURCE_DIR}/third_party/highs/include
        ${PROJECT_SOURCE_DIR}/third_party/highs/include/highs
)

target_link_libraries(cocoserve_lib
    PUBLIC
    protobuf::libprotobuf
    Threads::Threads
    ${PROJECT_SOURCE_DIR}/third_party/highs/lib/libhighs.a
    ${PROJECT_SOURCE_DIR}/third_party/highs/lib/libopenblas.a
    highs_compat
    ${CMAKE_DL_LIBS}
    m
    ZLIB::ZLIB
)

add_executable(server_main examples/server_main.cc)
target_link_libraries(server_main cocoserve_lib)

add_executable(worker_main examples/worker_main.cc)
target_link_libraries(worker_main cocoserve_lib)

add_executable(client_main examples/client_main.cc)
target_link_libraries(client_main cocoserve_lib)

add_executable(slo_ilp_scaling_benchmark tools/slo_ilp_scaling_benchmark.cc)
target_link_libraries(slo_ilp_scaling_benchmark cocoserve_lib)

add_executable(cocoserve_planner_overhead_benchmark tools/cocoserve_planner_overhead_benchmark.cc)
target_link_libraries(cocoserve_planner_overhead_benchmark cocoserve_lib)

enable_testing()

add_executable(test_profiler    tests/unit/test_profiler.cc)
target_link_libraries(test_profiler    cocoserve_lib gtest gtest_main)
add_test(NAME test_profiler    COMMAND test_profiler)

add_executable(test_task_queue  tests/unit/test_task_queue.cc)
target_link_libraries(test_task_queue  cocoserve_lib gtest gtest_main)
add_test(NAME test_task_queue  COMMAND test_task_queue)

add_executable(test_worker_registry tests/unit/test_worker_registry.cc)
target_link_libraries(test_worker_registry cocoserve_lib gtest gtest_main)
add_test(NAME test_worker_registry COMMAND test_worker_registry)

add_executable(test_client_metrics tests/unit/test_client_metrics.cc)
target_link_libraries(test_client_metrics cocoserve_lib gtest gtest_main)
add_test(NAME test_client_metrics COMMAND test_client_metrics)

add_executable(test_scheduler   tests/unit/test_scheduler.cc)
target_link_libraries(test_scheduler   cocoserve_lib gtest gtest_main)
add_test(NAME test_scheduler   COMMAND test_scheduler)

add_executable(test_proteus_scheduler tests/unit/test_proteus_scheduler.cc)
target_link_libraries(test_proteus_scheduler cocoserve_lib gtest gtest_main)
add_test(NAME test_proteus_scheduler COMMAND test_proteus_scheduler)

add_executable(test_cocoserve_scheduler tests/unit/test_cocoserve_scheduler.cc)
target_link_libraries(test_cocoserve_scheduler cocoserve_lib gtest gtest_main)
add_test(NAME test_cocoserve_scheduler COMMAND test_cocoserve_scheduler)

add_executable(test_shepherd_scheduler tests/unit/test_shepherd_scheduler.cc)
target_link_libraries(test_shepherd_scheduler cocoserve_lib gtest gtest_main)
add_test(NAME test_shepherd_scheduler COMMAND test_shepherd_scheduler)

add_executable(test_e2e tests/integration/test_e2e.cc)
target_link_libraries(test_e2e cocoserve_lib gtest gtest_main)
add_test(NAME test_e2e COMMAND test_e2e)

if(UNIX)
    add_test(
        NAME test_external_runner
        COMMAND bash
                "${PROJECT_SOURCE_DIR}/tests/integration/test_external_runner.sh"
                "${CMAKE_CURRENT_BINARY_DIR}"
                "${PROJECT_SOURCE_DIR}"
    )
    set_tests_properties(test_external_runner PROPERTIES TIMEOUT 20)
endif()
