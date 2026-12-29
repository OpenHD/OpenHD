cmake_minimum_required(VERSION 3.16.3)
project(OpenHD)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set_property(GLOBAL PROPERTY USE_FOLDERS ON)


# Allows to explicitly disable air support - removes a few dependencies
option(ENABLE_AIR "Enable air support" ON)
message("Air support enabled: ${ENABLE_AIR}")
if (ENABLE_AIR)
        add_definitions(-DENABLE_AIR)
endif ()

# USB discovery uses the Linux V4L2 API and sysfs on air units.
option(ENABLE_USB_CAMERAS "USB cameras support" ON)
option(OPENHD_MPP_ONLY "Build the native Rockchip video path without GStreamer" OFF)
if(OPENHD_MPP_ONLY)
    set(ENABLE_USB_CAMERAS OFF)
endif()
message("USB cameras enabled: ${ENABLE_USB_CAMERAS}")
if (ENABLE_USB_CAMERAS)
        add_definitions(-DENABLE_USB_CAMERAS)
endif ()

# Add subdirectories for libraries
add_subdirectory(ohd_common EXCLUDE_FROM_ALL)
add_subdirectory(ohd_interface EXCLUDE_FROM_ALL)
add_subdirectory(ohd_telemetry EXCLUDE_FROM_ALL)
add_subdirectory(ohd_video EXCLUDE_FROM_ALL)
if(ENABLE_AIR AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(wave_rpicam EXCLUDE_FROM_ALL ohd_interface/test/wave_rpicam.cpp)
    target_link_libraries(wave_rpicam PRIVATE OHDInterfaceLib OHDVideoLib)
endif()

# Suppress specific warnings
add_compile_options(-Wno-address-of-packed-member -Wno-cast-align)

# Here we build the single executable that makes up OpenHD.
# It depends on all the libraries we have just added above
add_executable(openhd main.cpp
        ohd_common/inc/config_paths.h
        ohd_common/src/config_paths.cpp)

# Explicitly link stdc++fs for GCC 8.x compatibility with std::filesystem
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9.0)
    target_link_libraries(openhd PRIVATE stdc++fs)
endif()

# Link the libraries
target_link_libraries(openhd PRIVATE OHDInterfaceLib OHDVideoLib OHDTelemetryLib OHDCommonLib)

# Check if libatomic is needed and available
include(CheckLibraryExists)
check_library_exists(atomic __atomic_fetch_add_1 "" HAVE_LIBATOMIC)

if (HAVE_LIBATOMIC)
    target_link_libraries(openhd PRIVATE atomic)
endif()

# Install the OpenHD executable
install(TARGETS openhd DESTINATION bin)
if(TARGET openhd-rpicam-frames)
    include(GNUInstallDirs)
    install(TARGETS openhd-rpicam-frames DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(FILES settings/generated/catalog.json
              settings/generated/platforms.json
              settings/generated/imagewriter-settings.json
        DESTINATION share/openhd/settings)

# Audio source used when an air unit has no capture device connected.
set(OPENHD_FALLBACK_AUDIO_FILE
    "${CMAKE_INSTALL_PREFIX}/share/openhd/audio/example.mp3")
target_compile_definitions(OHDVideoLib PRIVATE
    OPENHD_FALLBACK_AUDIO_FILE="${OPENHD_FALLBACK_AUDIO_FILE}")
install(FILES ohd_video/assets/example.mp3 DESTINATION share/openhd/audio)

# Install VEYE camera i2c tools
install(PROGRAMS scripts/veye_i2c_cmd/veye_mipi_i2c.sh scripts/veye_i2c_cmd/i2c_read scripts/veye_i2c_cmd/i2c_write DESTINATION bin)
