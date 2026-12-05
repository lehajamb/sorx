cmake_minimum_required(VERSION 3.20)

foreach(required_variable IN ITEMS
        SORX_TEST_BUILD_DIR
        SORX_TEST_GENERATOR
        SORX_TEST_EXPECT_QUICKFIX
        SORX_TEST_CTEST_COMMAND)
    if(NOT DEFINED ${required_variable} OR "${${required_variable}}" STREQUAL "")
        message(FATAL_ERROR "Missing install-consumer input: ${required_variable}")
    endif()
endforeach()

if(NOT DEFINED SORX_TEST_CONFIG OR SORX_TEST_CONFIG STREQUAL "")
    set(SORX_TEST_CONFIG Release)
endif()

set(SORX_TEST_ROOT
    "${SORX_TEST_BUILD_DIR}/release-evidence/install-consumer/${SORX_TEST_CONFIG}")
set(SORX_TEST_PREFIX "${SORX_TEST_ROOT}/prefix")
set(SORX_TEST_SOURCE "${SORX_TEST_ROOT}/source")
set(SORX_TEST_CONSUMER_BUILD "${SORX_TEST_ROOT}/build")

file(REMOVE_RECURSE "${SORX_TEST_ROOT}")
file(MAKE_DIRECTORY "${SORX_TEST_SOURCE}")

set(install_command
    "${CMAKE_COMMAND}"
    --install "${SORX_TEST_BUILD_DIR}"
    --prefix "${SORX_TEST_PREFIX}")
if(SORX_TEST_MULTI_CONFIG)
    list(APPEND install_command --config "${SORX_TEST_CONFIG}")
endif()
execute_process(
    COMMAND ${install_command}
    RESULT_VARIABLE install_result
    OUTPUT_VARIABLE install_output
    ERROR_VARIABLE install_error)
if(NOT install_result EQUAL 0)
    message(FATAL_ERROR
        "SORX install failed (${install_result})\n"
        "${install_output}\n${install_error}")
endif()

file(WRITE "${SORX_TEST_SOURCE}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.20)
project(sorx_installed_consumer LANGUAGES CXX)
include(CTest)
find_package(sorx 0.2 CONFIG REQUIRED PATHS "${SORX_TEST_PREFIX}" NO_DEFAULT_PATH)
add_executable(sorx_installed_consumer main.cpp)
target_link_libraries(
    sorx_installed_consumer
    PRIVATE
        sorx::core
        sorx::runtime
        sorx::adapters)
target_compile_definitions(
    sorx_installed_consumer
    PRIVATE
        SORX_CONSUMER_HAS_MD=1
        SORX_CONSUMER_HAS_MOCKX_MD=1)
if(SORX_TEST_EXPECT_QUICKFIX)
    target_link_libraries(sorx_installed_consumer PRIVATE sorx::quickfix)
    target_compile_definitions(
        sorx_installed_consumer
        PRIVATE
            SORX_CONSUMER_HAS_QUICKFIX=1
            SORX_CONSUMER_HAS_MOCKX_VENUE=1)
elseif(TARGET sorx::quickfix)
    message(FATAL_ERROR "Dependency-free package unexpectedly exports sorx::quickfix")
endif()
add_test(NAME sorx_installed_consumer_runs COMMAND sorx_installed_consumer)
foreach(app IN ITEMS sorxd sorxctl)
    add_test(
        NAME ${app}_installed_version
        COMMAND "${CMAKE_COMMAND}"
            "-Dapp_path=$<TARGET_FILE:sorx::${app}>"
            "-Dexpected_version=${app} ${sorx_VERSION}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_version.cmake")
endforeach()
]=])

file(WRITE "${SORX_TEST_SOURCE}/check_version.cmake" [=[
execute_process(
    COMMAND "${app_path}" --version
    RESULT_VARIABLE status
    OUTPUT_VARIABLE version
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT status STREQUAL "0" OR NOT version STREQUAL expected_version)
    message(FATAL_ERROR
        "${app_path} --version returned ${status} with '${version}', expected '${expected_version}'")
endif()
]=])

file(WRITE "${SORX_TEST_SOURCE}/main.cpp" [=[
#include <sorx/persistence/journal.hpp>
#include <sorx/route_rib.hpp>
#include <sorx/runtime.hpp>
#include <sorx/config.hpp>
#include <sorx/dataplane/route_kernel.hpp>
#include <sorx/fastpath/cancel_pipeline.hpp>
#include <sorx/fastpath/dispatch_pipeline.hpp>
#include <sorx/marketdata/fixed_l3_book.hpp>
#include <sorx/policy/adaptive_policy.hpp>
#include <sorx/protocol/session_auth.hpp>
#include <sorx/recorder/flight_recorder.hpp>
#include <sorx/recovery/recovery_ledger.hpp>
#include <sorx/risk/risk_kernel.hpp>
#include <sorx/telemetry/snapshot.hpp>
#if defined(SORX_CONSUMER_HAS_MD)
#include <sorx/md/feed_engine.hpp>
#endif
#if defined(SORX_CONSUMER_HAS_MOCKX_MD)
#include <sorx/adapters/mockx_md.hpp>
#include <sorx/adapters/mockx_md_session.hpp>
#endif
#if defined(SORX_CONSUMER_HAS_QUICKFIX)
#include <sorx/adapters/quickfix_session.hpp>
#endif
#if defined(SORX_CONSUMER_HAS_MOCKX_VENUE)
#include <sorx/adapters/mockx_venue_runtime.hpp>
#endif

#include <cstdint>
#include <span>
#include <type_traits>

int main() {
    static_assert(sorx::fastpath::kNormalVenueQueueCapacity == 64U);
    static_assert(sorx::policy::kMaximumAdaptiveCandidates == 32U);
    static_assert(sorx::recorder::kHotPathCommitIntentMaxBytes == 128U);
    static_assert(sorx::recorder::kRingFramSlotBytes == 176U);
    static_assert(sorx::fastpath::kTwoChildDispatchIntentBytes <=
                  sorx::recorder::kHotPathCommitIntentMaxBytes);
    static_assert(sorx::fastpath::kCancelCommitIntentBytes <=
                  sorx::recorder::kHotPathCommitIntentMaxBytes);
    static_assert(sorx::fastpath::kDispatchRecordVersion == 1U);
    static_assert(sorx::fastpath::kDispatchSchemaMagic == 0x53524450U);
    static_assert(sorx::recovery::kRecoveryCheckpointVersion == 1U);
    static_assert(std::is_trivially_copyable_v<sorx::recorder::CommitReceipt>);
    static_assert(sizeof(sorx::recorder::CommitReceipt) <= 160U);
    static_assert(sizeof(sorx::fastpath::AuthorizedFrame) <= 10U * 64U);
    sorx::RouteRib rib;
    const auto crc = sorx::persistence::crc32c(std::span<const std::byte>{});
    const sorx::recorder::DurableBatch batch;
    if (batch.record_count() != 0U) {
        return 5;
    }
    if (rib.set_admin(sorx::VenueId{1U}, sorx::AdminState::Down)) {
        return 1;
    }
#if defined(SORX_CONSUMER_HAS_MOCKX_MD)
    if (sorx::adapters::MockXMdSessionState::Stopped ==
        sorx::adapters::MockXMdSessionState::Failed) {
        return 3;
    }
#endif
#if defined(SORX_CONSUMER_HAS_MOCKX_VENUE)
    if (sorx::adapters::MockXVenueRuntimeState::Stopped ==
        sorx::adapters::MockXVenueRuntimeState::Failed) {
        return 4;
    }
#endif
    return crc == 0U ? 0 : 2;
}
]=])

set(configure_command
    "${CMAKE_COMMAND}"
    -S "${SORX_TEST_SOURCE}"
    -B "${SORX_TEST_CONSUMER_BUILD}"
    -G "${SORX_TEST_GENERATOR}"
    "-DSORX_TEST_PREFIX=${SORX_TEST_PREFIX}"
    "-DSORX_TEST_EXPECT_QUICKFIX=${SORX_TEST_EXPECT_QUICKFIX}")
if(DEFINED SORX_TEST_GENERATOR_PLATFORM AND
   NOT SORX_TEST_GENERATOR_PLATFORM STREQUAL "")
    list(APPEND configure_command -A "${SORX_TEST_GENERATOR_PLATFORM}")
endif()
if(DEFINED SORX_TEST_GENERATOR_TOOLSET AND
   NOT SORX_TEST_GENERATOR_TOOLSET STREQUAL "")
    list(APPEND configure_command -T "${SORX_TEST_GENERATOR_TOOLSET}")
endif()
foreach(tool IN ITEMS CXX_COMPILER RC_COMPILER MT)
    if(DEFINED SORX_TEST_${tool} AND
       NOT SORX_TEST_${tool} STREQUAL "" AND
       NOT SORX_TEST_${tool} MATCHES "-NOTFOUND$")
        list(APPEND configure_command
            "-DCMAKE_${tool}=${SORX_TEST_${tool}}")
    endif()
endforeach()
if(DEFINED SORX_TEST_MSVC_DEBUG_FORMAT AND
   NOT SORX_TEST_MSVC_DEBUG_FORMAT STREQUAL "")
    list(APPEND configure_command
        "-DCMAKE_POLICY_DEFAULT_CMP0141=NEW"
        "-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=${SORX_TEST_MSVC_DEBUG_FORMAT}")
endif()
if(SORX_TEST_MULTI_CONFIG)
    # Only one configuration was installed into this clean prefix. Restricting
    # the generated consumer prevents CMake from requesting non-installed
    # IMPORTED_LOCATION values for other multi-config variants.
    list(APPEND configure_command
        "-DCMAKE_CONFIGURATION_TYPES=${SORX_TEST_CONFIG}")
else()
    list(APPEND configure_command
        "-DCMAKE_BUILD_TYPE=${SORX_TEST_CONFIG}")
endif()

set(consumer_prefix_path "${SORX_TEST_PREFIX}")
if(DEFINED SORX_TEST_DEPENDENCY_PREFIX_PATH AND
   NOT SORX_TEST_DEPENDENCY_PREFIX_PATH STREQUAL "")
    list(APPEND consumer_prefix_path ${SORX_TEST_DEPENDENCY_PREFIX_PATH})
endif()
string(REPLACE ";" "\\;" consumer_prefix_argument "${consumer_prefix_path}")
list(APPEND configure_command
    "-DCMAKE_PREFIX_PATH=${consumer_prefix_argument}")
if(DEFINED SORX_TEST_QUICKFIX_ROOT AND
   NOT SORX_TEST_QUICKFIX_ROOT STREQUAL "")
    list(APPEND configure_command
        "-DQUICKFIX_ROOT=${SORX_TEST_QUICKFIX_ROOT}")
endif()
if(DEFINED SORX_TEST_QUICKFIX_DIR AND
   NOT SORX_TEST_QUICKFIX_DIR STREQUAL "")
    list(APPEND configure_command
        "-Dquickfix_DIR=${SORX_TEST_QUICKFIX_DIR}")
endif()
if(DEFINED SORX_TEST_TOOLCHAIN_FILE AND
   NOT SORX_TEST_TOOLCHAIN_FILE STREQUAL "")
    list(APPEND configure_command
        "-DCMAKE_TOOLCHAIN_FILE=${SORX_TEST_TOOLCHAIN_FILE}")
endif()

execute_process(
    COMMAND ${configure_command}
    RESULT_VARIABLE configure_result
    OUTPUT_VARIABLE configure_output
    ERROR_VARIABLE configure_error)
if(NOT configure_result EQUAL 0)
    message(FATAL_ERROR
        "Installed SORX consumer configure failed (${configure_result})\n"
        "${configure_output}\n${configure_error}")
endif()

set(build_command
    "${CMAKE_COMMAND}"
    --build "${SORX_TEST_CONSUMER_BUILD}"
    --parallel)
if(SORX_TEST_MULTI_CONFIG)
    list(APPEND build_command --config "${SORX_TEST_CONFIG}")
endif()
execute_process(
    COMMAND ${build_command}
    RESULT_VARIABLE build_result
    OUTPUT_VARIABLE build_output
    ERROR_VARIABLE build_error)
if(NOT build_result EQUAL 0)
    message(FATAL_ERROR
        "Installed SORX consumer build failed (${build_result})\n"
        "${build_output}\n${build_error}")
endif()

set(test_command
    "${SORX_TEST_CTEST_COMMAND}"
    --test-dir "${SORX_TEST_CONSUMER_BUILD}"
    --output-on-failure)
if(SORX_TEST_MULTI_CONFIG)
    list(APPEND test_command -C "${SORX_TEST_CONFIG}")
endif()
execute_process(
    COMMAND ${test_command}
    RESULT_VARIABLE test_result
    OUTPUT_VARIABLE test_output
    ERROR_VARIABLE test_error)
if(NOT test_result EQUAL 0)
    message(FATAL_ERROR
        "Installed SORX consumer test failed (${test_result})\n"
        "${test_output}\n${test_error}")
endif()

message(STATUS
    "Installed SORX package configured, linked, and ran a clean consumer")
