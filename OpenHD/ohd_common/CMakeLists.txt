cmake_minimum_required(VERSION 3.16.3)
project(OHDCommon)

if (TARGET OHDCommonLib)
    message(STATUS "OHDCommonLib already built")
    return()
endif()

#----------------------------------------------------------------------------------------------------------------------
# General settings and options
#----------------------------------------------------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Suppress warnings related to nlohmann::json on some compilers
add_compile_options(-Wno-psabi)

include(${CMAKE_CURRENT_LIST_DIR}/../cmake/OpenHDTests.cmake)

add_library(OHDCommonLib STATIC) # Initialized below
add_library(OHDCommonLib::OHDCommonLib ALIAS OHDCommonLib)

# All builds from dev-release are development releases, including source archives
# and detached CI checkouts that have no branch metadata or image marker.
option(OPENHD_DEVELOPMENT_BUILD "Enable development-release defaults" ON)
target_compile_definitions(OHDCommonLib PRIVATE
    OPENHD_DEVELOPMENT_BUILD=$<BOOL:${OPENHD_DEVELOPMENT_BUILD}>)

#----------------------------------------------------------------------------------------------------------------------
# Explicitly link stdc++fs for GCC 8.x compatibility with std::filesystem
#----------------------------------------------------------------------------------------------------------------------
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9.0)
    target_link_libraries(OHDCommonLib PRIVATE stdc++fs)
endif()

#----------------------------------------------------------------------------------------------------------------------
# Dependencies: spdlog and nlohmann::json
#----------------------------------------------------------------------------------------------------------------------
set(SPDLOG_MASTER_PROJECT OFF)
set(SPDLOG_PROJECT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/lib/spdlog)
set(SPDLOG_SOURCES_DIRECTORY ${SPDLOG_PROJECT_DIRECTORY}/src)

set(spdlog_sources
    "${SPDLOG_SOURCES_DIRECTORY}/bundled_fmtlib_format.cpp"
)

target_precompile_headers(OHDCommonLib PRIVATE ${SPDLOG_PROJECT_DIRECTORY}/include/spdlog/spdlog.h)
target_include_directories(OHDCommonLib PUBLIC ${SPDLOG_PROJECT_DIRECTORY}/include)

# Add nlohmann::json
add_subdirectory(lib/json)
target_link_libraries(OHDCommonLib PUBLIC nlohmann_json::nlohmann_json)

# Add pthread support
find_package(Threads REQUIRED)
target_link_libraries(OHDCommonLib PUBLIC Threads::Threads)
target_link_libraries(OHDCommonLib PUBLIC ${CMAKE_DL_LIBS})

# Embedded sysroots without curses retain normal stdout logging.
option(OPENHD_ENABLE_NCURSES "Build the interactive terminal dashboard" ON)
if(OPENHD_ENABLE_NCURSES)
    find_package(Curses QUIET)
    if(CURSES_FOUND)
        target_compile_definitions(OHDCommonLib PRIVATE OPENHD_HAVE_CURSES)
        target_include_directories(OHDCommonLib PRIVATE ${CURSES_INCLUDE_DIRS})
        target_link_libraries(OHDCommonLib PUBLIC ${CURSES_LIBRARIES})
        add_executable(test_ncurses_ui EXCLUDE_FROM_ALL
            test/test_ncurses_ui.cpp)
        target_compile_definitions(test_ncurses_ui PRIVATE OPENHD_HAVE_CURSES)
        target_include_directories(test_ncurses_ui PRIVATE inc ${CURSES_INCLUDE_DIRS})
        target_link_libraries(test_ncurses_ui PRIVATE OHDCommonLib ${CURSES_LIBRARIES} Threads::Threads)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9.0)
            target_link_libraries(test_ncurses_ui PRIVATE stdc++fs)
        endif()
        # The dashboard needs a terminal; script(1) provides a pseudo-terminal.
        find_program(OPENHD_SCRIPT_EXECUTABLE script)
        if(OPENHD_SCRIPT_EXECUTABLE)
            openhd_add_test(test_ncurses_ui
                # script -c takes shell text, so quote the path for build dirs with spaces.
                COMMAND ${OPENHD_SCRIPT_EXECUTABLE} -q -e -c "'$<TARGET_FILE:test_ncurses_ui>'" /dev/null
                ENVIRONMENT TERM=xterm)
        endif()
    else()
        message(STATUS "Curses unavailable: using plain console logging")
    endif()
endif()

#----------------------------------------------------------------------------------------------------------------------
# Sources
#----------------------------------------------------------------------------------------------------------------------
set(sources
    "src/openhd_util.cpp"
    "src/openhd_util_filesystem.cpp"
    "src/openhd_naming.cpp"
    "src/openhd_settings_persistent.cpp"
    "src/openhd_profile.cpp"
    "src/openhd_platform.cpp"
    "src/openhd_spdlog.cpp"
    "src/openhd_ncurses_ui.cpp"
    "src/openhd_reboot_util.cpp"
    "src/openhd_config.cpp"
    "src/openhd_util_async.cpp"
    "src/openhd_external_device.cpp"
    "src/openhd_action_handler.cpp"
    "src/openhd_telemetry_recorder.cpp"
    "src/openhd_udp.cpp"
    "src/openhd_tcp.cpp"
    "src/openhd_sock.cpp"
    "src/openhd_buttons.cpp"
    "src/openhd_settings_imp.cpp"
    "src/openhd_sysutil_settings_adapter.cpp"
    "src/openhd_settings_directories.cpp"
    "src/openhd_settings_persistent.cpp"
    "src/openhd_util_time.cpp"
    "src/openhd_bitrate.cpp"
    "src/openhd_thermal.cpp"
    "src/openhd_plugin_manager.cpp"
    "src/config_paths.cpp"
)

source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${sources})

#----------------------------------------------------------------------------------------------------------------------
# Target configuration
#----------------------------------------------------------------------------------------------------------------------
target_sources(OHDCommonLib PRIVATE ${sources})
target_include_directories(OHDCommonLib PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/inc/>")
target_include_directories(OHDCommonLib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../settings/generated
    ${CMAKE_CURRENT_SOURCE_DIR}/../settings/include)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_custom_target(check_settings_catalog
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/../settings/tools/generate.py --check)
add_dependencies(OHDCommonLib check_settings_catalog)
add_executable(test_metadata_ftp ../settings/tests/test_metadata_ftp.cpp)
target_include_directories(test_metadata_ftp PRIVATE ../settings/include)
install(FILES ../settings/generated/catalog.json DESTINATION share/openhd/settings)
install(FILES ../settings/generated/imagewriter-settings.json DESTINATION share/openhd/settings)

install(FILES inc/openhd_plugin.h DESTINATION include/openhd)

set_target_properties(OHDCommonLib PROPERTIES
    SOVERSION ${PROJECT_VERSION_MAJOR}
    VERSION ${PROJECT_VERSION}
    LINKER_LANGUAGE CXX
)

#----------------------------------------------------------------------------------------------------------------------
# Test Executables
#----------------------------------------------------------------------------------------------------------------------
add_executable(test_openhd_util test/test_openhd_util.cpp)
target_link_libraries(test_openhd_util OHDCommonLib)

add_executable(test_ohd_reboot test/test_ohd_reboot.cpp)
target_link_libraries(test_ohd_reboot OHDCommonLib)

add_executable(test_config test/test_config.cpp)
target_link_libraries(test_config OHDCommonLib)

add_executable(test_logging test/test_logging.cpp)
target_link_libraries(test_logging OHDCommonLib)

# Not part of the main interface but useful for debugging
add_executable(test_openhd_async test/test_openhd_async.cpp)
target_link_libraries(test_openhd_async OHDCommonLib)

add_executable(test_tcp_server test/test_tcp_server.cpp)
target_link_libraries(test_tcp_server OHDCommonLib)

add_executable(test_tcp_host_lifetime test/test_tcp_host_lifetime.cpp)
target_link_libraries(test_tcp_host_lifetime OHDCommonLib)

add_executable(test_openhd_plugin test/test_openhd_plugin.cpp)
target_link_libraries(test_openhd_plugin OHDCommonLib)

add_executable(test_analyze_results test/test_analyze_results.cpp)
target_link_libraries(test_analyze_results OHDCommonLib)

add_executable(test_bandwidth_allocation test/test_bandwidth_allocation.cpp)
target_include_directories(test_bandwidth_allocation PRIVATE inc)
target_compile_options(test_bandwidth_allocation PRIVATE -UNDEBUG)

add_executable(test_arming_state test/test_arming_state.cpp)
target_link_libraries(test_arming_state OHDCommonLib)
target_compile_options(test_arming_state PRIVATE -UNDEBUG)

# The headless fallback (no curses in the sysroot) must stay warning-free.
add_library(openhd_ncurses_headless_check OBJECT EXCLUDE_FROM_ALL src/openhd_ncurses_ui.cpp)
target_include_directories(openhd_ncurses_headless_check PRIVATE inc lib/spdlog/include)
target_compile_options(openhd_ncurses_headless_check PRIVATE -Wall -Wextra -Werror)
add_dependencies(openhd_tests openhd_ncurses_headless_check)

#----------------------------------------------------------------------------------------------------------------------
# Unit tests run by `make test` (ctest -L unit)
#----------------------------------------------------------------------------------------------------------------------
openhd_add_test(test_openhd_util)
openhd_add_test(test_config)
openhd_add_test(test_analyze_results)
openhd_add_test(test_arming_state)
openhd_add_test(test_bandwidth_allocation)
openhd_add_test(test_metadata_ftp)
openhd_add_test(test_openhd_plugin)
openhd_add_test(test_tcp_host_lifetime)
# Fresh directories and forced persistent logs, so a failed initialisation
# fails the test instead of silently skipping its checks.
set(OPENHD_TEST_LOGGING_DIR ${CMAKE_CURRENT_BINARY_DIR}/test_logging.d)
add_test(NAME test_logging_clean
    COMMAND ${CMAKE_COMMAND} -E remove_directory ${OPENHD_TEST_LOGGING_DIR})
set_tests_properties(test_logging_clean PROPERTIES LABELS unit FIXTURES_SETUP test_logging_dirs)
openhd_add_test(test_logging ARGS enabled ENVIRONMENT
    OPENHD_TEST_RECORDINGS_DIR=${OPENHD_TEST_LOGGING_DIR}/rec
    OPENHD_LOG_CONTROL_DIR=${OPENHD_TEST_LOGGING_DIR}/ctl
    OPENHD_FORCE_PERSISTENT_LOGS=1)
set_tests_properties(test_logging PROPERTIES FIXTURES_REQUIRED test_logging_dirs)
