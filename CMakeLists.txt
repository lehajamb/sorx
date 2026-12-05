cmake_minimum_required(VERSION 3.20)

project(sorx VERSION 0.2.0 LANGUAGES CXX)

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(Threads REQUIRED)

option(SORX_ENABLE_QUICKFIX "Build the QuickFIX session adapter" OFF)
option(SORX_ENABLE_INTEGRATION "Enable multi-MockX integration tests" OFF)
option(SORX_BUILD_APPLIANCE "Build the SORX appliance process binaries" ON)
set(SORX_MOCKX_ROOT "" CACHE PATH "Path to the sibling MockX repository")

function(sorx_target_defaults target)
    target_compile_features(${target} PUBLIC cxx_std_20)
    target_include_directories(
        ${target}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    if(MSVC)
        target_compile_options(
            ${target}
            PRIVATE /W4 /WX /permissive- /EHsc /Zc:__cplusplus)
        target_compile_definitions(
            ${target}
            PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    else()
        target_compile_options(
            ${target}
            PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endfunction()

# Optimized CMake configurations define NDEBUG by default. Every compiled
# CTest executable explicitly undefines it so assert-based acceptance checks
# retain identical semantics in Debug, Release, and RelWithDebInfo.
function(sorx_enable_test_assertions target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /UNDEBUG)
    else()
        target_compile_options(${target} PRIVATE -UNDEBUG)
    endif()
endfunction()

add_library(
    sorx_core
    STATIC
        src/route_rib.cpp
        src/routing_policy.cpp
        src/order_core.cpp
        src/transcript.cpp
        src/policy/adaptive_policy.cpp
        src/risk/risk_kernel.cpp
        src/marketdata/fixed_l3_book.cpp
        src/marketdata/feed_arbiter.cpp)
add_library(sorx::core ALIAS sorx_core)
set_target_properties(sorx_core PROPERTIES EXPORT_NAME core)
sorx_target_defaults(sorx_core)

add_library(
    sorx_runtime
    STATIC
        src/config.cpp
        src/persistence/journal.cpp
        src/recorder/flight_recorder.cpp
        src/dataplane/route_kernel.cpp
        src/fastpath/contracts.cpp
        src/fastpath/dispatch_pipeline.cpp
        src/fastpath/cancel_pipeline.cpp
        src/fastpath/risk_dispatch_pipeline.cpp
        src/recovery/fast_recovery.cpp
        src/recovery/risk_dispatch_recovery.cpp
        src/feed_engine.cpp
        src/appliance/device_config.cpp
        src/appliance/app_main.cpp
        src/runtime.cpp)
add_library(sorx::runtime ALIAS sorx_runtime)
set_target_properties(sorx_runtime PROPERTIES EXPORT_NAME runtime)
sorx_target_defaults(sorx_runtime)
target_link_libraries(
    sorx_runtime
    PUBLIC
        sorx_core
        Threads::Threads)

add_library(
    sorx_adapters
    STATIC
        src/protocol/sobp_v1.cpp
        src/protocol/session_auth.cpp
        src/adapters/mockx_fix44.cpp
        src/adapters/mockx_md.cpp
        src/adapters/mockx_md_session.cpp)
add_library(sorx::adapters ALIAS sorx_adapters)
set_target_properties(sorx_adapters PROPERTIES EXPORT_NAME adapters)
sorx_target_defaults(sorx_adapters)
target_link_libraries(
    sorx_adapters
    PUBLIC
        sorx_runtime
    PRIVATE
        Threads::Threads)
if(WIN32)
    target_link_libraries(sorx_adapters PRIVATE ws2_32)
endif()

if(SORX_ENABLE_QUICKFIX)
    list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
    find_package(quickfix CONFIG QUIET)
    foreach(quickfix_target IN ITEMS
            quickfix
            quickfix::quickfix
            QuickFIX::quickfix)
        if(TARGET ${quickfix_target} AND NOT TARGET QuickFIX::QuickFIX)
            add_library(QuickFIX::QuickFIX ALIAS ${quickfix_target})
        endif()
    endforeach()
    if(NOT TARGET QuickFIX::QuickFIX)
        find_package(QuickFIX REQUIRED MODULE)
    endif()

    add_library(
        sorx_quickfix
        STATIC
            src/adapters/quickfix_session.cpp
            src/adapters/mockx_venue_runtime.cpp)
    add_library(sorx::quickfix ALIAS sorx_quickfix)
    set_target_properties(sorx_quickfix PROPERTIES EXPORT_NAME quickfix)
    sorx_target_defaults(sorx_quickfix)
    target_link_libraries(
        sorx_quickfix
        PUBLIC
            sorx_runtime
            sorx_adapters
        PRIVATE
            QuickFIX::QuickFIX
            Threads::Threads)
    if(WIN32)
        target_link_libraries(sorx_quickfix PRIVATE ws2_32)
    endif()
endif()

if(SORX_ENABLE_INTEGRATION)
    add_executable(
        sorx_multi_mockx_demo
        examples/multi_mockx/main.cpp)
    sorx_target_defaults(sorx_multi_mockx_demo)
    target_link_libraries(
        sorx_multi_mockx_demo
        PRIVATE sorx_runtime sorx_adapters)
endif()

if(SORX_BUILD_APPLIANCE)
    function(sorx_add_appliance_executable target source output_name)
        add_executable(${target} ${source})
        sorx_target_defaults(${target})
        target_link_libraries(${target} PRIVATE sorx_runtime)
        set_target_properties(${target} PROPERTIES OUTPUT_NAME ${output_name})
    endfunction()

    sorx_add_appliance_executable(sorxd apps/sorxd.cpp sorxd)
    sorx_add_appliance_executable(sorxctl apps/sorxctl.cpp sorxctl)
endif()

if(BUILD_TESTING)
    add_library(
        sorx_test_process_policy
        OBJECT tests/test_process_policy.cpp)
    sorx_target_defaults(sorx_test_process_policy)
endif()

function(sorx_add_test target source)
    add_executable(${target} ${source})
    target_sources(
        ${target}
        PRIVATE $<TARGET_OBJECTS:sorx_test_process_policy>)
    sorx_target_defaults(${target})
    sorx_enable_test_assertions(${target})
    target_link_libraries(${target} PRIVATE ${ARGN})
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES TIMEOUT 120)
endfunction()

if(BUILD_TESTING)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(
            NAME sorx_device_config_schema_contract
            COMMAND
                "${Python3_EXECUTABLE}"
                -X dev
                -W error
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_device_config_schema_contract.py"
                --self-test)
        set_tests_properties(
            sorx_device_config_schema_contract
            PROPERTIES TIMEOUT 30)
    else()
        message(
            STATUS
            "Python3 not found; DeviceConfigV2 schema drift test is disabled")
    endif()

    sorx_add_test(
        sorx_support_primitives_tests
        tests/support_primitives_tests.cpp
        sorx_core)
    sorx_add_test(sorx_routing_tests tests/routing_tests.cpp sorx_core)
    sorx_add_test(
        sorx_allocation_property_tests
        tests/allocation_property_tests.cpp
        sorx_core)
    sorx_add_test(sorx_config_tests tests/config_tests.cpp sorx_runtime)
    sorx_add_test(sorx_order_core_tests tests/order_core_tests.cpp sorx_core)
    sorx_add_test(
        sorx_dispatch_lifecycle_tests
        tests/dispatch_lifecycle_tests.cpp
        sorx_core)
    sorx_add_test(
        sorx_risk_conservation_tests
        tests/risk_conservation_tests.cpp
        sorx_core)
    sorx_add_test(
        sorx_recovery_state_tests
        tests/recovery_state_tests.cpp
        sorx_core)
    sorx_add_test(sorx_transcript_tests tests/transcript_tests.cpp sorx_core)
    sorx_add_test(
        sorx_runtime_queue_tests
        tests/runtime_queue_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_runtime_tests
        tests/runtime_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_runtime_concurrency_tests
        tests/runtime_concurrency_tests.cpp
        sorx_runtime)
    set_tests_properties(
        sorx_runtime_concurrency_tests
        PROPERTIES TIMEOUT 60)
    sorx_add_test(
        sorx_crash_matrix_tests
        tests/crash_matrix_tests.cpp
        sorx_runtime)
    set_tests_properties(
        sorx_crash_matrix_tests
        PROPERTIES TIMEOUT 120)
    sorx_add_test(
        sorx_mockx_fix44_tests
        tests/mockx_fix44_tests.cpp
        sorx_adapters)
    sorx_add_test(
        sorx_venue_conversion_tests
        tests/venue_conversion_tests.cpp
        sorx_adapters)
    sorx_add_test(
        sorx_wire_identity_tests
        tests/wire_identity_tests.cpp
        sorx_adapters)
    sorx_add_test(
        sorx_journal_tests
        tests/journal_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_flight_recorder_foundation_tests
        tests/flight_recorder_foundation_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_appliance_protocol_tests
        tests/appliance_protocol_tests.cpp
        sorx_adapters)
    sorx_add_test(
        sorx_appliance_cli_tests
        tests/appliance_cli_tests.cpp
        sorx_runtime)
    target_compile_definitions(
        sorx_appliance_cli_tests
        PRIVATE SORX_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    sorx_add_test(
        sorx_session_auth_tests
        tests/session_auth_tests.cpp
        sorx_adapters)
    sorx_add_test(
        sorx_fastpath_contract_tests
        tests/fastpath_contract_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_dispatch_pipeline_tests
        tests/dispatch_pipeline_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_cancel_pipeline_tests
        tests/cancel_pipeline_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_risk_dispatch_pipeline_tests
        tests/risk_dispatch_pipeline_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_fast_recovery_tests
        tests/fast_recovery_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_risk_dispatch_recovery_tests
        tests/risk_dispatch_recovery_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_telemetry_snapshot_tests
        tests/telemetry_snapshot_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_dataplane_foundation_tests
        tests/dataplane_foundation_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_dataplane_equivalence_tests
        tests/dataplane_equivalence_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_marketdata_foundation_tests
        tests/marketdata_foundation_tests.cpp
        sorx_core)
    sorx_add_test(
        sorx_risk_kernel_foundation_tests
        tests/risk_kernel_foundation_tests.cpp
        sorx_core)
    sorx_add_test(
        sorx_adaptive_policy_tests
        tests/adaptive_policy_tests.cpp
        sorx_core)
    sorx_add_test(
        sorx_adaptive_route_integration_tests
        tests/adaptive_route_integration_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_feed_engine_tests
        tests/feed_engine_tests.cpp
        sorx_runtime)
    sorx_add_test(
        sorx_mockx_md_tests
        tests/mockx_md_tests.cpp
        sorx_adapters)
    sorx_add_test(
        sorx_mockx_md_session_tests
        tests/mockx_md_session_tests.cpp
        sorx_adapters)
    set_tests_properties(
        sorx_mockx_md_session_tests
        PROPERTIES TIMEOUT 120)

    sorx_add_test(
        sorx_public_validation_tests
        tests/public_validation_tests.cpp
        sorx_adapters)
    target_compile_definitions(
        sorx_public_validation_tests
        PRIVATE SORX_PUBLIC_VALIDATION_HAS_MD_CORE=1)

    if(SORX_ENABLE_QUICKFIX)
        sorx_add_test(
            sorx_quickfix_session_tests
            tests/quickfix_session_tests.cpp
            sorx_quickfix)
        sorx_add_test(
            sorx_quickfix_store_recovery_tests
            tests/quickfix_store_recovery_tests.cpp
            sorx_quickfix
            QuickFIX::QuickFIX)
        if(WIN32)
            target_link_libraries(
                sorx_quickfix_store_recovery_tests
                PRIVATE ws2_32)
        endif()
        sorx_add_test(
            sorx_mockx_venue_runtime_tests
            tests/mockx_venue_runtime_tests.cpp
            sorx_quickfix)
        set_tests_properties(
            sorx_mockx_venue_runtime_tests
            PROPERTIES TIMEOUT 120)
    endif()
    if(SORX_ENABLE_INTEGRATION)
        sorx_add_test(
            sorx_multi_mockx_tests
            tests/multi_mockx_tests.cpp
            sorx_adapters)
    endif()

    set(
        SORX_CORE_LINK_GRAPH_FILE
        "${CMAKE_CURRENT_BINARY_DIR}/release-evidence/sorx_core_link_graph_$<CONFIG>.txt")
    set(SORX_CORE_LINK_GRAPH_CONTENT
"target=sorx_core
type=$<TARGET_PROPERTY:sorx_core,TYPE>
sources=$<JOIN:$<TARGET_PROPERTY:sorx_core,SOURCES>,|>
link_libraries=$<JOIN:$<TARGET_PROPERTY:sorx_core,LINK_LIBRARIES>,|>
interface_link_libraries=$<JOIN:$<TARGET_PROPERTY:sorx_core,INTERFACE_LINK_LIBRARIES>,|>
compile_features=$<JOIN:$<TARGET_PROPERTY:sorx_core,COMPILE_FEATURES>,|>
interface_compile_features=$<JOIN:$<TARGET_PROPERTY:sorx_core,INTERFACE_COMPILE_FEATURES>,|>
")
    file(
        GENERATE
        OUTPUT "${SORX_CORE_LINK_GRAPH_FILE}"
        CONTENT "${SORX_CORE_LINK_GRAPH_CONTENT}")
    add_test(
        NAME sorx_core_protocol_boundary
        COMMAND
            "${CMAKE_COMMAND}"
            "-DSORX_LINK_GRAPH_FILE=${SORX_CORE_LINK_GRAPH_FILE}"
            -P
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/core_protocol_boundary.cmake")
endif()

set(sorx_install_targets
    sorx_core
    sorx_runtime
    sorx_adapters)
if(TARGET sorx_quickfix)
    list(APPEND sorx_install_targets sorx_quickfix)
endif()
if(SORX_BUILD_APPLIANCE)
    list(
        APPEND sorx_install_targets
        sorxd
        sorxctl)
endif()

install(
    TARGETS ${sorx_install_targets}
    EXPORT sorxTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(
    DIRECTORY include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING
    PATTERN "*.hpp")
install(
    DIRECTORY schemas/
    DESTINATION ${CMAKE_INSTALL_DATADIR}/sorx/schemas)
install(
    DIRECTORY deploy/
    DESTINATION ${CMAKE_INSTALL_DATADIR}/sorx/deploy)
install(
    DIRECTORY configs/appliance/
    DESTINATION ${CMAKE_INSTALL_DATADIR}/sorx/configs/appliance)
install(
    FILES
        README.md
        docs/APPLIANCE_IMPLEMENTATION.md
        docs/HARDWARE_QUALIFICATION.md
    DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/sorx)
install(
    EXPORT sorxTargets
    FILE sorxTargets.cmake
    NAMESPACE sorx::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sorx)

set(SORX_PACKAGE_WITH_QUICKFIX ${SORX_ENABLE_QUICKFIX})
configure_package_config_file(
    cmake/sorxConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/sorxConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sorx)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/sorxConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(
    FILES
        "${CMAKE_CURRENT_BINARY_DIR}/sorxConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/sorxConfigVersion.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/FindQuickFIX.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sorx)

if(BUILD_TESTING)
    get_property(SORX_TEST_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    add_test(
        NAME sorx_install_consumer_smoke
        COMMAND
            "${CMAKE_COMMAND}"
            "-DSORX_TEST_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DSORX_TEST_CONFIG=$<CONFIG>"
            "-DSORX_TEST_GENERATOR=${CMAKE_GENERATOR}"
            "-DSORX_TEST_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
            "-DSORX_TEST_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
            # Keep a single-config nested consumer on the exact compiler/SDK
            # architecture used to produce the installed libraries.
            "-DSORX_TEST_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
            "-DSORX_TEST_RC_COMPILER=${CMAKE_RC_COMPILER}"
            "-DSORX_TEST_MT=${CMAKE_MT}"
            "-DSORX_TEST_MSVC_DEBUG_FORMAT=${CMAKE_MSVC_DEBUG_INFORMATION_FORMAT}"
            "-DSORX_TEST_MULTI_CONFIG=${SORX_TEST_MULTI_CONFIG}"
            "-DSORX_TEST_DEPENDENCY_PREFIX_PATH=${CMAKE_PREFIX_PATH}"
            "-DSORX_TEST_QUICKFIX_ROOT=${QUICKFIX_ROOT}"
            "-DSORX_TEST_QUICKFIX_DIR=${quickfix_DIR}"
            "-DSORX_TEST_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
            "-DSORX_TEST_CTEST_COMMAND=${CMAKE_CTEST_COMMAND}"
            -P
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/SorxInstallConsumerTest.cmake")
    set_tests_properties(sorx_install_consumer_smoke PROPERTIES TIMEOUT 180)
endif()
