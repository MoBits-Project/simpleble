cmake_minimum_required(VERSION 3.21)
project(simpleble_backend_selection_tests LANGUAGES CXX)

enable_testing()
include(GenerateExportHeader)
get_filename_component(SIMPLEBLE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

# Compile the production frontend with fake factories. No platform Bluetooth
# implementation, D-Bus service, adapter, or GoogleTest installation is needed.
set(BACKEND_SELECTION_SOURCE
    "${SIMPLEBLE_SOURCE_DIR}/src/frontends/base/Backend.cpp"
    CACHE FILEPATH "Backend frontend to exercise (override for regression verification)")

function(add_backend_selection_target name linux plain)
    add_library(${name}_frontend STATIC
        "${BACKEND_SELECTION_SOURCE}"
        "${SIMPLEBLE_SOURCE_DIR}/src/Config.cpp"
        "${SIMPLEBLE_SOURCE_DIR}/src/Exceptions.cpp")
    generate_export_header(${name}_frontend BASE_NAME simpleble
        EXPORT_FILE_NAME "generated/${name}/simpleble/export.h")
    target_compile_features(${name}_frontend PUBLIC cxx_std_17)
    target_compile_definitions(${name}_frontend PUBLIC
        SIMPLEBLE_STATIC_DEFINE FMT_HEADER_ONLY
        SIMPLEBLE_BACKEND_LINUX=${linux} SIMPLEBLE_BACKEND_PLAIN=${plain}
        SIMPLEBLE_BACKEND_WINDOWS=0 SIMPLEBLE_BACKEND_ANDROID=0
        SIMPLEBLE_BACKEND_MACOS=0 SIMPLEBLE_BACKEND_IOS=0)
    target_include_directories(${name}_frontend PUBLIC
        "${CMAKE_CURRENT_BINARY_DIR}/generated/${name}"
        "${SIMPLEBLE_SOURCE_DIR}/include"
        "${SIMPLEBLE_SOURCE_DIR}/src"
        "${SIMPLEBLE_SOURCE_DIR}/src/builders"
        "${SIMPLEBLE_SOURCE_DIR}/src/backends/common"
        "${SIMPLEBLE_SOURCE_DIR}/../dependencies/external"
        "${SIMPLEBLE_SOURCE_DIR}/../dependencies/internal/include")
    add_executable(${name} test_backend_selection.cpp)
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin")
    target_link_libraries(${name} PRIVATE ${name}_frontend)
endfunction()

add_backend_selection_target(backend_selection_linux 1 0)
add_backend_selection_target(backend_selection_plain 0 1)

# Each case starts a fresh process, respecting Config's before-first-use contract.
add_test(NAME linux_default_legacy COMMAND backend_selection_linux default)
add_test(NAME linux_explicit_legacy COMMAND backend_selection_linux legacy)
add_test(NAME linux_explicit_new COMMAND backend_selection_linux new)
add_test(NAME linux_unused_new_may_fail COMMAND backend_selection_linux legacy reject-unselected)
add_test(NAME linux_unused_legacy_may_fail COMMAND backend_selection_linux new reject-unselected)
add_test(NAME linux_legacy_with_dongl COMMAND backend_selection_linux legacy dongl)
add_test(NAME linux_new_with_dongl COMMAND backend_selection_linux new dongl)
add_test(NAME plain_ignores_legacy_selection COMMAND backend_selection_plain default reject-unselected)
add_test(NAME plain_ignores_new_selection COMMAND backend_selection_plain new reject-unselected dongl)

# Optional Linux check against an already-built static library. Compile the two
# Agent implementations here so their current header initializers are exercised.
set(SIMPLEBLE_AGENT_TEST_LIBRARY "" CACHE FILEPATH "Existing Linux libsimpleble.a for agent tests")
if(SIMPLEBLE_AGENT_TEST_LIBRARY)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(DBUS REQUIRED IMPORTED_TARGET dbus-1)
    find_package(Threads REQUIRED)
    add_executable(agent_capabilities
        test_agent_capabilities.cpp
        "${SIMPLEBLE_SOURCE_DIR}/../simplebluez/src/standard/Agent.cpp"
        "${SIMPLEBLE_SOURCE_DIR}/src/backends/linux_legacy/src/Agent.cpp")
    target_compile_features(agent_capabilities PRIVATE cxx_std_17)
    target_include_directories(agent_capabilities PRIVATE
        "${SIMPLEBLE_SOURCE_DIR}/../simplebluez/include"
        "${SIMPLEBLE_SOURCE_DIR}/../simpledbus/include"
        "${SIMPLEBLE_SOURCE_DIR}/src/backends/linux_legacy/include"
        "${SIMPLEBLE_SOURCE_DIR}/../dependencies/external"
        "${SIMPLEBLE_SOURCE_DIR}/../dependencies/internal/include")
    target_link_libraries(agent_capabilities PRIVATE
        "${SIMPLEBLE_AGENT_TEST_LIBRARY}" PkgConfig::DBUS Threads::Threads)
    add_test(NAME agent_new_capabilities COMMAND agent_capabilities new)
    add_test(NAME agent_legacy_capabilities COMMAND agent_capabilities legacy)
endif()
