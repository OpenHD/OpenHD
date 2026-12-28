cmake_minimum_required(VERSION 3.16.3)
project(OpenHD-Interface)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include(nexmon/install.cmake)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Set the CMAKE_MODULE_PATH to include the directory where FindPoco.cmake is located
set(CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake/modules" ${CMAKE_MODULE_PATH})

# Only needed when we build this submodule manually
add_subdirectory(../ohd_common commonlib EXCLUDE_FROM_ALL)

option(OPENHD_ENABLE_DEVOURER
       "Use OpenIPC Devourer as the default backend for supported Realtek USB radios"
       ON)
if(NOT OPENHD_ENABLE_DEVOURER)
    message(FATAL_ERROR "OpenHD requires Devourer for broadcast USB radios")
endif()
if(OPENHD_ENABLE_DEVOURER)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/lib/devourer/CMakeLists.txt")
        set(DEVOURER_PCIE OFF CACHE BOOL "" FORCE)
        set(DEVOURER_LOG_MAX_LEVEL INFO CACHE STRING "" FORCE)
        add_subdirectory(lib/devourer devourer EXCLUDE_FROM_ALL)
        option(OPENHD_DEVOURER_QUEUE_TRIAL "Allow per-backend Devourer TX experiments via environment" OFF)
        if(OPENHD_DEVOURER_QUEUE_TRIAL)
            target_compile_definitions(devourer PRIVATE OPENHD_DEVOURER_QUEUE_TRIAL=1)
        endif()
    else()
        message(FATAL_ERROR
            "OPENHD_ENABLE_DEVOURER=ON but lib/devourer is missing; run git submodule update --init --recursive")
    endif()
endif()

# Build and include wifibroadcast
include(lib/wifibroadcast/wifibroadcast/WBLib.cmake)

# Find the Poco package (using the custom FindPoco.cmake file)
find_package(Poco REQUIRED COMPONENTS Foundation Net) # Add other components if needed

add_library(OHDInterfaceLib STATIC) # initialized below
add_library(OHDInterfaceLib::OHDInterfaceLib ALIAS OHDInterfaceLib)

set(ARTOSYN_SDK_ROOT "" CACHE PATH "Path to Artosyn SDK root")
set(ARTOSYN_SDK_LIB "" CACHE FILEPATH "Path to libar8030_client.a/.so")
set(ARTOSYN_SDK_DAEMON "" CACHE FILEPATH "Path to Artosyn daemon binary")
set(ARTOSYN_SDK_TUNTAP "" CACHE FILEPATH "Path to Artosyn tuntap_bb helper binary")

set(sources
    src/wifi_card_discovery.cpp
    src/nexmon_scout.cpp
    src/wb_link_nexmon.cpp
    src/ohd_interface.cpp
    src/usb_tether_listener.cpp
    src/wb_link.cpp
    src/video_crypto.cpp
    src/wifi_hotspot.cpp
    src/wb_link_helper.cpp
    src/wifi_command_helper.cpp
    src/wifi_card.cpp
    src/wb_link_manager.cpp
    src/networking_settings.cpp
    src/wb_link_settings.cpp
    src/wifi_client.cpp
    src/microhard_link.cpp
    src/ethernet_link.cpp
    src/wave_link.cpp
    src/lte_link.cpp
    src/ethernet_manager.cpp
    src/lan_platform_announcer.cpp
    src/multi_link.cpp
)

if(OPENHD_ENABLE_DEVOURER)
    list(APPEND sources src/devourer_usb_device_probe.cpp)
    # Link devourer to OHDInterfaceLib to get its include directories
    target_link_libraries(OHDInterfaceLib PUBLIC devourer)
endif()

if (NOT ARTOSYN_SDK_ROOT AND DEFINED ENV{ARTOSYN_SDK_ROOT})
    set(ARTOSYN_SDK_ROOT "$ENV{ARTOSYN_SDK_ROOT}" CACHE PATH "Path to Artosyn host_drv SDK root" FORCE)
endif()
if (NOT ARTOSYN_SDK_LIB AND DEFINED ENV{ARTOSYN_SDK_LIB})
    set(ARTOSYN_SDK_LIB "$ENV{ARTOSYN_SDK_LIB}" CACHE FILEPATH "Path to libar8030_client.a/.so" FORCE)
endif()
if (NOT ARTOSYN_SDK_DAEMON AND DEFINED ENV{ARTOSYN_SDK_DAEMON})
    set(ARTOSYN_SDK_DAEMON "$ENV{ARTOSYN_SDK_DAEMON}" CACHE FILEPATH "Path to Artosyn daemon binary" FORCE)
endif()
if (NOT ARTOSYN_SDK_TUNTAP AND DEFINED ENV{ARTOSYN_SDK_TUNTAP})
    set(ARTOSYN_SDK_TUNTAP "$ENV{ARTOSYN_SDK_TUNTAP}" CACHE FILEPATH "Path to Artosyn tuntap_bb helper binary" FORCE)
endif()

set(_enable_artosyn OFF)
set(_artosyn_sdk_libs)
set(_artosyn_disable_reason "")
set(_artosyn_source_root "")

# Older vendor drops wrap the SDK in host_drv/.  The maintained L4 Linux SDK
# uses app/, com/, daemon/, and install/ directly at its repository root.
if (ARTOSYN_SDK_ROOT)
    if (EXISTS "${ARTOSYN_SDK_ROOT}/host_drv/app/ar8030")
        set(_artosyn_source_root "${ARTOSYN_SDK_ROOT}/host_drv")
    elseif (EXISTS "${ARTOSYN_SDK_ROOT}/app/ar8030" AND
            EXISTS "${ARTOSYN_SDK_ROOT}/com")
        set(_artosyn_source_root "${ARTOSYN_SDK_ROOT}")
    endif()
endif()

if (ARTOSYN_SDK_ROOT AND NOT ARTOSYN_SDK_LIB)
    set(_artosyn_lib_candidates
        "${_artosyn_source_root}/install/bin/libar8030_client.a"
        "${_artosyn_source_root}/install/bin/libar8030_client.so"
        "${_artosyn_source_root}/install/lib/libar8030_client.a"
        "${_artosyn_source_root}/install/lib/libar8030_client.so"
        "${_artosyn_source_root}/build/app/ar8030/libar8030_client.a"
        "${_artosyn_source_root}/build/app/ar8030/libar8030_client.so"
        "${_artosyn_source_root}/app/ar8030/libar8030_client.a"
        "${_artosyn_source_root}/app/ar8030/libar8030_client.so"
        "${ARTOSYN_SDK_ROOT}/lib/libar8030_client.a"
        "${ARTOSYN_SDK_ROOT}/lib/libar8030_client.so"
        "${ARTOSYN_SDK_ROOT}/libar8030_client.a"
        "${ARTOSYN_SDK_ROOT}/libar8030_client.so"
    )
    foreach(_candidate IN LISTS _artosyn_lib_candidates)
        if (EXISTS "${_candidate}")
            set(ARTOSYN_SDK_LIB "${_candidate}" CACHE FILEPATH "Path to libar8030_client.a/.so" FORCE)
            break()
        endif()
    endforeach()
endif()

set(_artosyn_include_dirs)
if (ARTOSYN_SDK_ROOT AND ARTOSYN_SDK_LIB)
    if (NOT _artosyn_source_root)
        set(_artosyn_disable_reason
            "invalid ARTOSYN_SDK_ROOT (${ARTOSYN_SDK_ROOT}); expected app/ar8030 directly or under host_drv"
        )
    endif()
    if (NOT _artosyn_disable_reason)
        set(_artosyn_include_candidates
            "${_artosyn_source_root}/app/ar8030"
            "${_artosyn_source_root}/com"
            "${_artosyn_source_root}/install/include"
        )
        foreach(_candidate IN LISTS _artosyn_include_candidates)
            if (EXISTS "${_candidate}" AND IS_DIRECTORY "${_candidate}")
                list(APPEND _artosyn_include_dirs "${_candidate}")
            endif()
        endforeach()
        list(REMOVE_DUPLICATES _artosyn_include_dirs)
        if (NOT _artosyn_include_dirs)
            set(_artosyn_disable_reason
                "invalid ARTOSYN_SDK_ROOT (${ARTOSYN_SDK_ROOT}); expected Artosyn SDK include directories"
            )
        endif()
    endif()
    if (NOT _artosyn_disable_reason)
        set(_artosyn_sdk_libs ${ARTOSYN_SDK_LIB})
        # The static CX485 SDK separates the socket, timer and ioctl helpers
        # into a sibling archive. Preserve explicit multi-library selections.
        list(LENGTH _artosyn_sdk_libs _artosyn_lib_count)
        if (_artosyn_lib_count EQUAL 1 AND ARTOSYN_SDK_LIB MATCHES "/libar8030_client[.]a$")
            get_filename_component(_artosyn_lib_dir "${ARTOSYN_SDK_LIB}" DIRECTORY)
            if (EXISTS "${_artosyn_lib_dir}/libcom.a")
                list(APPEND _artosyn_sdk_libs "${_artosyn_lib_dir}/libcom.a")
            endif()
        endif()
        if (NOT _artosyn_sdk_libs)
            set(_artosyn_disable_reason "invalid ARTOSYN_SDK_LIB (${ARTOSYN_SDK_LIB})")
        endif()
    endif()
    if (NOT _artosyn_disable_reason)
        foreach(_artosyn_lib IN LISTS _artosyn_sdk_libs)
            if (NOT EXISTS "${_artosyn_lib}")
                set(_artosyn_disable_reason "missing ARTOSYN_SDK_LIB entry: ${_artosyn_lib}")
                break()
            endif()
        endforeach()
    endif()
    if (NOT _artosyn_disable_reason)
        set(_enable_artosyn ON)
    endif()
elseif (ARTOSYN_SDK_ROOT OR ARTOSYN_SDK_LIB)
    set(_artosyn_disable_reason
        "incomplete Artosyn configuration (need both ARTOSYN_SDK_ROOT and ARTOSYN_SDK_LIB)"
    )
endif()

if (NOT _enable_artosyn)
    if (_artosyn_disable_reason)
        message(WARNING "Artosyn integration disabled: ${_artosyn_disable_reason}")
    else()
        message(STATUS "Artosyn SDK not resolved; Artosyn integration disabled.")
    endif()
endif()

if (_enable_artosyn)
    if (NOT ARTOSYN_SDK_DAEMON)
        set(_artosyn_daemon_candidates
            "${_artosyn_source_root}/app/ar8030/artosyn_daemon"
            "${_artosyn_source_root}/app/ar8030/ar8030_daemon"
            "${_artosyn_source_root}/app/ar8030/artlinkd"
            "${_artosyn_source_root}/app/ar8030/bbd"
            "${_artosyn_source_root}/app/ar8030/bb_daemon"
            "${_artosyn_source_root}/daemon/daemon"
            "${_artosyn_source_root}/build/daemon/l4_daemon"
            "${_artosyn_source_root}/build/daemon/daemon"
            "${_artosyn_source_root}/install/bin/l4_daemon"
            "${_artosyn_source_root}/install/bin/artosyn_daemon"
            "${_artosyn_source_root}/install/bin/ar8030_daemon"
            "${_artosyn_source_root}/install/bin/artlinkd"
            "${_artosyn_source_root}/install/bin/bbd"
            "${_artosyn_source_root}/install/bin/bb_daemon"
            "${_artosyn_source_root}/install/bin/daemon"
        )
        foreach(_daemon_candidate IN LISTS _artosyn_daemon_candidates)
            if (EXISTS "${_daemon_candidate}" AND NOT IS_DIRECTORY "${_daemon_candidate}")
                set(ARTOSYN_SDK_DAEMON "${_daemon_candidate}" CACHE FILEPATH "Path to Artosyn daemon binary" FORCE)
                break()
            endif()
        endforeach()
        if (NOT ARTOSYN_SDK_DAEMON)
            file(GLOB_RECURSE _artosyn_daemon_recursive
                "${_artosyn_source_root}/*l4_daemon*"
                "${_artosyn_source_root}/*artosyn_daemon*"
                "${_artosyn_source_root}/*ar8030_daemon*"
                "${_artosyn_source_root}/*artlinkd*"
                "${_artosyn_source_root}/*bb_daemon*"
                "${_artosyn_source_root}/*bbd"
                "${_artosyn_source_root}/*/daemon")
            foreach(_daemon_candidate IN LISTS _artosyn_daemon_recursive)
                if (EXISTS "${_daemon_candidate}" AND NOT IS_DIRECTORY "${_daemon_candidate}")
                    set(ARTOSYN_SDK_DAEMON "${_daemon_candidate}" CACHE FILEPATH "Path to Artosyn daemon binary" FORCE)
                    break()
                endif()
            endforeach()
        endif()
    endif()
    if (NOT ARTOSYN_SDK_TUNTAP)
        set(_artosyn_tuntap_candidates
            "${_artosyn_source_root}/install/bin/l4_tuntap"
            "${_artosyn_source_root}/install/dev_helper/tuntap_bb"
            "${_artosyn_source_root}/dev_helper/tuntap_bb"
            "${_artosyn_source_root}/build/dev_helper/tuntap_bb"
        )
        foreach(_tuntap_candidate IN LISTS _artosyn_tuntap_candidates)
            if (EXISTS "${_tuntap_candidate}" AND NOT IS_DIRECTORY "${_tuntap_candidate}")
                set(ARTOSYN_SDK_TUNTAP "${_tuntap_candidate}" CACHE FILEPATH "Path to Artosyn tuntap_bb helper binary" FORCE)
                break()
            endif()
        endforeach()
        if (NOT ARTOSYN_SDK_TUNTAP)
            file(GLOB_RECURSE _artosyn_tuntap_recursive
                "${_artosyn_source_root}/*l4_tuntap*"
                "${_artosyn_source_root}/*tuntap_bb*")
            foreach(_tuntap_candidate IN LISTS _artosyn_tuntap_recursive)
                if (EXISTS "${_tuntap_candidate}" AND NOT IS_DIRECTORY "${_tuntap_candidate}")
                    set(ARTOSYN_SDK_TUNTAP "${_tuntap_candidate}" CACHE FILEPATH "Path to Artosyn tuntap_bb helper binary" FORCE)
                    break()
                endif()
            endforeach()
        endif()
    endif()

    set(_artosyn_runtime_libs)
    foreach(_artosyn_lib IN LISTS _artosyn_sdk_libs)
        if (_artosyn_lib MATCHES "\\.so(\\..*)?$")
            list(APPEND _artosyn_runtime_libs "${_artosyn_lib}")
        endif()
    endforeach()
    set(_artosyn_extra_runtime_lib_candidates
        "${_artosyn_source_root}/com/libcom.so"
        "${_artosyn_source_root}/build/com/libcom.so"
        "${_artosyn_source_root}/install/bin/libcom.so"
    )
    foreach(_candidate IN LISTS _artosyn_extra_runtime_lib_candidates)
        if (EXISTS "${_candidate}" AND NOT IS_DIRECTORY "${_candidate}")
            list(APPEND _artosyn_runtime_libs "${_candidate}")
        endif()
    endforeach()
    file(GLOB _artosyn_runtime_glob_candidates
        "${_artosyn_source_root}/app/ar8030/*.so"
        "${_artosyn_source_root}/app/ar8030/*.so.*"
        "${_artosyn_source_root}/build/app/ar8030/*.so"
        "${_artosyn_source_root}/build/app/ar8030/*.so.*"
        "${_artosyn_source_root}/install/bin/*.so"
        "${_artosyn_source_root}/install/bin/*.so.*"
        "${_artosyn_source_root}/install/lib/*.so"
        "${_artosyn_source_root}/install/lib/*.so.*"
        "${_artosyn_source_root}/com/*.so"
        "${_artosyn_source_root}/com/*.so.*"
        "${_artosyn_source_root}/build/com/*.so"
        "${_artosyn_source_root}/build/com/*.so.*")
    foreach(_candidate IN LISTS _artosyn_runtime_glob_candidates)
        if (EXISTS "${_candidate}" AND NOT IS_DIRECTORY "${_candidate}")
            list(APPEND _artosyn_runtime_libs "${_candidate}")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _artosyn_runtime_libs)

    list(APPEND sources src/artosyn_link.cpp src/artosyn_link_settings.cpp)
    target_compile_definitions(OHDInterfaceLib PUBLIC OHD_ENABLE_ARTOSYN=1)
    target_include_directories(OHDInterfaceLib PUBLIC ${_artosyn_include_dirs})
    target_link_libraries(OHDInterfaceLib PUBLIC ${_artosyn_sdk_libs})

    if (ARTOSYN_SDK_DAEMON AND EXISTS "${ARTOSYN_SDK_DAEMON}")
        get_filename_component(_artosyn_daemon_name "${ARTOSYN_SDK_DAEMON}" NAME)
        if (_artosyn_daemon_name STREQUAL "daemon" OR
            _artosyn_daemon_name STREQUAL "l4_daemon")
            install(PROGRAMS "${ARTOSYN_SDK_DAEMON}" DESTINATION bin RENAME artosyn_daemon)
        else()
            install(PROGRAMS "${ARTOSYN_SDK_DAEMON}" DESTINATION bin)
        endif()
    else()
        message(WARNING "Artosyn daemon binary not found in SDK; runtime autostart may fail unless an external service provides it.")
    endif()
    if (ARTOSYN_SDK_TUNTAP AND EXISTS "${ARTOSYN_SDK_TUNTAP}")
        install(PROGRAMS "${ARTOSYN_SDK_TUNTAP}" DESTINATION bin RENAME tuntap_bb)
    else()
        message(WARNING "Artosyn tuntap_bb binary not found in SDK; runtime LAN tunnel helper may be unavailable.")
    endif()

    foreach(_runtime_lib IN LISTS _artosyn_runtime_libs)
        if (EXISTS "${_runtime_lib}")
            install(FILES "${_runtime_lib}" DESTINATION lib)
        endif()
    endforeach()
endif()

source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${sources})

include(CMakePackageConfigHelpers)
target_sources(OHDInterfaceLib PRIVATE ${sources})

target_include_directories(OHDInterfaceLib
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/inc>")

# Find and link POCO libraries
target_include_directories(OHDInterfaceLib PUBLIC ${Poco_INCLUDE_DIRS})
target_link_libraries(OHDInterfaceLib PUBLIC Poco::Foundation Poco::Net)

# Link with other libraries
target_link_libraries(OHDInterfaceLib PUBLIC OHDCommonLib)
target_link_libraries(OHDInterfaceLib PUBLIC ${CMAKE_DL_LIBS})

# needed to set wifi cards to monitor mode and more
# include(cmake/FindLibNL.cmake)
# target_include_directories(OHDInterfaceLib PRIVATE ${LibNL_INCLUDE_DIR})
# target_link_libraries(OHDInterfaceLib PRIVATE ${LibNL_LIBRARIES})

target_include_directories(OHDInterfaceLib PUBLIC inc/)
target_link_libraries(OHDInterfaceLib PUBLIC ${WB_TARGET_LINK_LIBRARIES})
if(OPENHD_ENABLE_DEVOURER)
    target_compile_definitions(OHDInterfaceLib PUBLIC OHD_ENABLE_DEVOURER=1)
endif()
# target_include_directories(OHDInterfaceLib PUBLIC ${WB_INCLUDE_DIRECTORIES})

# For some reason, otherwise pi complains about threads
find_package(Threads REQUIRED)
target_link_libraries(OHDInterfaceLib PUBLIC Threads::Threads)

# Custom testing
add_executable(test_interface test/test_interface.cpp)
target_link_libraries(test_interface OHDInterfaceLib)

if(OPENHD_ENABLE_DEVOURER)
    add_executable(test_devourer_usb_device_probe test/test_devourer_usb_device_probe.cpp)
    target_link_libraries(test_devourer_usb_device_probe OHDInterfaceLib)
    target_compile_options(test_devourer_usb_device_probe PRIVATE -UNDEBUG)
    target_sources(test_devourer_usb_device_probe PRIVATE ../ohd_common/src/config_paths.cpp)
    add_executable(test_nexmon_scout test/test_nexmon_scout.cpp)
    target_link_libraries(test_nexmon_scout OHDInterfaceLib)
    target_compile_options(test_nexmon_scout PRIVATE -UNDEBUG)
    target_sources(test_nexmon_scout PRIVATE ../ohd_common/src/config_paths.cpp)
    add_executable(test_nexmon_live test/test_nexmon_live.cpp)
    target_link_libraries(test_nexmon_live OHDInterfaceLib)
    target_sources(test_nexmon_live PRIVATE ../ohd_common/src/config_paths.cpp)
    add_executable(test_nexmon_devourer test/test_nexmon_devourer.cpp)
    target_link_libraries(test_nexmon_devourer OHDInterfaceLib)
    target_sources(test_nexmon_devourer PRIVATE ../ohd_common/src/config_paths.cpp)
endif()

add_executable(test_usb_tether_listener test/test_usb_tether_listener.cpp)
target_link_libraries(test_usb_tether_listener OHDInterfaceLib)

add_executable(test_ethernet_listener test/test_ethernet_listener.cpp)
target_link_libraries(test_ethernet_listener OHDInterfaceLib)

add_executable(test_wifi_hotspot test/test_wifi_hotspot.cpp)
target_link_libraries(test_wifi_hotspot OHDInterfaceLib)

add_executable(test_wifi_commands test/test_wifi_commands.cpp)
target_link_libraries(test_wifi_commands OHDInterfaceLib)

add_executable(test_wifi_set_channel test/test_wifi_set_channel.cpp)
target_link_libraries(test_wifi_set_channel OHDInterfaceLib)

add_executable(test_wb_auto_rate EXCLUDE_FROM_ALL test/test_wb_auto_rate.cpp)
add_executable(test_wb_link_rate_helper test/test_wb_link_rate_helper.cpp)
target_link_libraries(test_wb_link_rate_helper OHDInterfaceLib)

add_executable(test_multi_link test/test_multi_link.cpp)
target_link_libraries(test_multi_link OHDInterfaceLib)

add_executable(test_microhard_config test/test_microhard_config.cpp)
target_link_libraries(test_microhard_config OHDInterfaceLib)
target_compile_options(test_microhard_config PRIVATE -UNDEBUG)

add_executable(test_wifi_card_recovery test/test_wifi_card_recovery.cpp)
target_link_libraries(test_wifi_card_recovery OHDInterfaceLib)
target_compile_options(test_wifi_card_recovery PRIVATE -UNDEBUG)

# The production OpenHD executable supplies these platform paths at its top
# level. Standalone interface tests need the same implementation themselves.
set(OPENHD_INTERFACE_TEST_TARGETS
    test_interface
    test_usb_tether_listener
    test_ethernet_listener
    test_wifi_hotspot
    test_wifi_commands
    test_wifi_set_channel
    test_wb_link_rate_helper
    test_multi_link
    test_microhard_config
    test_wifi_card_recovery)
foreach(test_target IN LISTS OPENHD_INTERFACE_TEST_TARGETS)
    target_sources(${test_target} PRIVATE ../ohd_common/src/config_paths.cpp)
endforeach()

# Standalone Ethernet diagnostics tests require no radio hardware.
add_executable(test_ethernet_metrics test/test_ethernet_metrics.cpp)
target_include_directories(test_ethernet_metrics PRIVATE inc ../ohd_common/inc)
target_link_libraries(test_ethernet_metrics PRIVATE Threads::Threads)
target_compile_options(test_ethernet_metrics PRIVATE -UNDEBUG)

add_executable(test_wb_video_latency test/test_wb_video_latency.cpp)
target_include_directories(test_wb_video_latency PRIVATE ../ohd_common/inc)
target_link_libraries(test_wb_video_latency PRIVATE Threads::Threads)
target_compile_options(test_wb_video_latency PRIVATE -UNDEBUG)
add_test(NAME test_wb_video_latency COMMAND test_wb_video_latency)

add_executable(test_channel_switch_announcement_guard test/test_channel_switch_announcement_guard.cpp)
target_include_directories(test_channel_switch_announcement_guard PRIVATE inc)
target_compile_options(test_channel_switch_announcement_guard PRIVATE -UNDEBUG)
add_test(NAME test_channel_switch_announcement_guard COMMAND test_channel_switch_announcement_guard)

add_executable(test_rc_range_mapping test/test_rc_range_mapping.cpp)
target_include_directories(test_rc_range_mapping PRIVATE inc)
target_compile_options(test_rc_range_mapping PRIVATE -UNDEBUG)
add_test(NAME test_rc_range_mapping COMMAND test_rc_range_mapping)

add_executable(test_rc_profile_persistence test/test_rc_profile_persistence.cpp)
target_link_libraries(test_rc_profile_persistence PRIVATE OHDInterfaceLib)
target_sources(test_rc_profile_persistence PRIVATE ../ohd_common/src/config_paths.cpp)
target_compile_options(test_rc_profile_persistence PRIVATE -UNDEBUG)
add_test(NAME test_rc_profile_persistence COMMAND test_rc_profile_persistence)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(video_crypto_test_plugin MODULE EXCLUDE_FROM_ALL test/video_crypto_test_plugin.cpp)
    add_library(video_crypto_test_incomplete MODULE EXCLUDE_FROM_ALL test/video_crypto_test_plugin.cpp)
    target_compile_definitions(video_crypto_test_incomplete PRIVATE OPENHD_TEST_CRYPTO_INCOMPLETE)
    add_executable(test_video_crypto EXCLUDE_FROM_ALL
                   test/test_video_crypto.cpp ../ohd_common/src/config_paths.cpp)
    target_link_libraries(test_video_crypto PRIVATE OHDInterfaceLib)
    add_dependencies(test_video_crypto video_crypto_test_plugin video_crypto_test_incomplete)
    add_test(NAME test_video_crypto COMMAND test_video_crypto
             $<TARGET_FILE:video_crypto_test_plugin>
             $<TARGET_FILE:video_crypto_test_incomplete>)
endif()

add_executable(test_ascent_bandwidth test/test_ascent_bandwidth.cpp)
target_include_directories(test_ascent_bandwidth PRIVATE inc)
target_compile_options(test_ascent_bandwidth PRIVATE -UNDEBUG)
add_test(NAME test_ascent_bandwidth COMMAND test_ascent_bandwidth)

add_executable(test_wave_smartlink test/test_wave_smartlink.cpp)
target_include_directories(test_wave_smartlink PRIVATE inc ../ohd_common/inc)
target_compile_options(test_wave_smartlink PRIVATE -UNDEBUG)
add_test(NAME test_wave_smartlink COMMAND test_wave_smartlink)

# Shielded two-board fixture. Requires a prepared Wave service and a lab issuer.
add_executable(wave_bench EXCLUDE_FROM_ALL test/wave_bench.cpp)
target_link_libraries(wave_bench PRIVATE OHDInterfaceLib)
