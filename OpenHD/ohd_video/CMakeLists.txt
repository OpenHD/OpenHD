cmake_minimum_required(VERSION 3.16.3)
project(OHDVideoLib)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/OpenHDTests.cmake)

# If we build this module standalone for testing, always support air -
# otherwise, testing kinda doesn't make sense. The option might already be set to off
# by the OpenHD main executable CMakeLists.txt file - in which case this does nothing
# Same for managed cameras support
option(ENABLE_AIR "Enable air support" ON)
option(ENABLE_USB_CAMERAS "USB cameras support" ON)
option(ENABLE_LIBCAMERA "libcamera support" ON)
option(ENABLE_GSTREAMER "Enable GStreamer support" ON)
option(OPENHD_MPP_GSTREAMER_AUDIO "Enable GStreamer audio in native MPP-only video builds" OFF)
option(OPENHD_REQUIRE_NATIVE_MPP "Require native Rockchip MPP in X21 builds" OFF)
option(OPENHD_PICO_MPI "Use RV1103/RV1106 native Rockit VI/VENC and RKAIQ" OFF)
find_package(PkgConfig REQUIRED)

find_program(PYTHON_EXECUTABLE NAMES python3 python)
if(NOT PYTHON_EXECUTABLE)
    message(FATAL_ERROR "python3 or python is required to generate camera registry")
endif()

set(CAMERA_REGISTRY_JSON ${CMAKE_CURRENT_SOURCE_DIR}/misc/camera_registry.json)
set(GENERATED_CAMERA_REGISTRY_HEADER ${CMAKE_CURRENT_BINARY_DIR}/camera_registry_generated.h)

add_custom_command(
    OUTPUT ${GENERATED_CAMERA_REGISTRY_HEADER}
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_camera_registry.py
            --input ${CAMERA_REGISTRY_JSON}
            --output ${GENERATED_CAMERA_REGISTRY_HEADER}
    DEPENDS ${CAMERA_REGISTRY_JSON} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_camera_registry.py
    COMMENT "Generating camera registry from JSON"
    VERBATIM
)

add_custom_target(generate_camera_registry DEPENDS ${GENERATED_CAMERA_REGISTRY_HEADER})
add_executable(test_camera_bitrate_limits test/test_camera_bitrate_limits.cpp)
add_dependencies(test_camera_bitrate_limits generate_camera_registry)
target_include_directories(test_camera_bitrate_limits PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/inc ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../ohd_common/inc)
target_compile_options(test_camera_bitrate_limits PRIVATE -UNDEBUG)

add_library(OHDVideoLib STATIC
        inc/rpi_hdmi_to_csi_v4l2_helper.h
        src/openhd_rtp.cpp
        inc/openhd_rtp.h) # initialized below
add_library(OHDVideoLib::OHDVideoLib ALIAS OHDVideoLib)

# Only needed when building this submodule manually
add_subdirectory(../ohd_common commonlib EXCLUDE_FROM_ALL)

# from https://mavlink.io/en/mavgen_c/
#You can supress the warnings in CMake using
add_compile_options(-Wno-address-of-packed-member -Wno-cast-align)

set(sources
    src/ohd_video_ground.cpp
    #src/gst_recorder.cpp
    #src/gst_recording_demuxer.cpp
)

list(APPEND sources
        librtp/src/rtp-h264-pack.c
        librtp/src/rtp-h265-pack.c
        librtp/src/rtp-packet.c
        librtp/src/rtp-payload.c
        librtp/src/rtp-h264-bitstream.c
)

if(ENABLE_AIR)
    # Only if air support is enabled, link all the air-only related libraries and
    # build the part(s) required for air
    list(APPEND sources
            src/camerastream.cpp
            src/gst_camera_process.cpp
            src/camera_discovery.cpp
            src/nxp_v4l2_stream.cpp
            src/ip_camera_network.cpp
            src/matroska_recorder.cpp
            src/ohd_video_air.cpp
            src/rtp_eof_helper.cpp
            src/camera_holder.cpp
            src/zero3w_isp_controls.cpp
            src/ohd_video_air_generic_settings.cpp
            src/validate_settings.cpp
            src/usb_thermal_cam_helper.cpp
            src/libcamera_app_stream.cpp
    )
    target_compile_definitions(OHDVideoLib PUBLIC OPENHD_NXP_V4L2_PRESENT)

    option(OPENHD_ENABLE_ORQA_HANTRO "Use direct shared-buffer Hantro encoding for ORQA cameras" ON)
    if(OPENHD_ENABLE_ORQA_HANTRO)
        find_path(ORQA_HANTRO_INCLUDE_DIR hevcencapi.h PATH_SUFFIXES hantro_VC8000E_enc)
        find_library(ORQA_HANTRO_LIBRARY NAMES hantro_vc8000e)
        if(ORQA_HANTRO_INCLUDE_DIR AND ORQA_HANTRO_LIBRARY)
            add_library(openhd_orqa_hantro STATIC src/orqa_hantro_encoder.cpp)
            target_include_directories(openhd_orqa_hantro PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/inc)
            target_include_directories(openhd_orqa_hantro PRIVATE ${ORQA_HANTRO_INCLUDE_DIR})
            target_link_libraries(openhd_orqa_hantro PUBLIC ${ORQA_HANTRO_LIBRARY})
            # Older ORQA SDKs lack this optional diagnostic API. Check both
            # the declaration and library symbol with the selected toolchain.
            include(CheckCXXSourceCompiles)
            include(CMakePushCheckState)
            cmake_push_check_state(RESET)
            set(CMAKE_REQUIRED_INCLUDES ${ORQA_HANTRO_INCLUDE_DIR})
            set(CMAKE_REQUIRED_LIBRARIES ${ORQA_HANTRO_LIBRARY})
            check_cxx_source_compiles("
                #include <cstdint>
                extern \"C\" {
                #define bool uint32_t
                #include <hevcencapi.h>
                #undef bool
                }
                int main() {
                    int qp = 0;
                    return VCEncGetAverageQp(nullptr, &qp);
                }
                " OPENHD_HANTRO_HAS_AVERAGE_QP)
            cmake_pop_check_state()
            if(OPENHD_HANTRO_HAS_AVERAGE_QP)
                target_compile_definitions(openhd_orqa_hantro PRIVATE OPENHD_HANTRO_HAS_AVERAGE_QP)
            endif()
            target_link_libraries(OHDVideoLib PRIVATE openhd_orqa_hantro)
            target_compile_definitions(OHDVideoLib PRIVATE OPENHD_ORQA_HANTRO_PRESENT)
            add_executable(test_orqa_hantro test/test_orqa_hantro.cpp)
            target_link_libraries(test_orqa_hantro PRIVATE openhd_orqa_hantro)
            add_executable(test_orqa_orientation test/test_orqa_orientation.cpp)
            target_include_directories(test_orqa_orientation PRIVATE inc)
            message(STATUS "ORQA direct Hantro shared-buffer encoder enabled")
        else()
            message(STATUS "ORQA Hantro SDK unavailable; native NXP V4L2 encoder retained")
        endif()
    endif()

    if(ENABLE_GSTREAMER AND NOT OPENHD_MPP_ONLY)
        list(APPEND sources src/gstreamerstream.cpp src/gst_video_output.cpp)
        target_compile_definitions(OHDVideoLib PUBLIC OPENHD_GST_VIDEO_OUTPUT)
        target_compile_definitions(OHDVideoLib PUBLIC OPENHD_GSTREAMER_PRESENT)
    elseif(OPENHD_MPP_ONLY)
        target_compile_definitions(OHDVideoLib PUBLIC OPENHD_MPP_ONLY)
    endif()

    if(ENABLE_GSTREAMER AND (NOT OPENHD_MPP_ONLY OR OPENHD_MPP_GSTREAMER_AUDIO))
        set(OPENHD_GSTREAMER_AUDIO_PRESENT ON)
        list(APPEND sources src/gstaudiostream.cpp)
        target_compile_definitions(OHDVideoLib PRIVATE OPENHD_GSTREAMER_AUDIO_PRESENT)
        pkg_search_module(gstreamer REQUIRED IMPORTED_TARGET gstreamer-1.0>=1.4)
        pkg_search_module(gstreamer-app REQUIRED IMPORTED_TARGET gstreamer-app-1.0>=1.4)
        target_link_libraries(OHDVideoLib PRIVATE PkgConfig::gstreamer PkgConfig::gstreamer-app)
    endif()

    # Native RV1126(B) encoder. Set ROCKCHIP_MPP_INCLUDE_DIR explicitly when
    # cross compiling against a runtime-only sysroot (which often contains the
    # library but not the development headers).
    find_path(ROCKCHIP_MPP_INCLUDE_DIR rk_mpi.h
              PATH_SUFFIXES rockchip mpp)
    find_library(ROCKCHIP_MPP_LIBRARY NAMES rockchip_mpp)
    if(OPENHD_PICO_MPI)
        find_path(PICO_MPI_INCLUDE_DIR rk_mpi_vi.h REQUIRED)
        find_library(PICO_MPI_LIBRARY NAMES rockit REQUIRED)
        find_path(PICO_RKAIQ_INCLUDE_DIR rk_aiq_user_api2_sysctl.h PATH_SUFFIXES rkaiq/uAPI2 REQUIRED)
        find_library(PICO_RKAIQ_LIBRARY NAMES rkaiq REQUIRED)
        get_filename_component(PICO_RKAIQ_ROOT "${PICO_RKAIQ_INCLUDE_DIR}" DIRECTORY)
        list(APPEND sources src/luckfox_mpi_stream.cpp)
        target_include_directories(OHDVideoLib PRIVATE ${PICO_MPI_INCLUDE_DIR}
            ${PICO_RKAIQ_ROOT} ${PICO_RKAIQ_ROOT}/uAPI2 ${PICO_RKAIQ_ROOT}/common
            ${PICO_RKAIQ_ROOT}/xcore ${PICO_RKAIQ_ROOT}/algos ${PICO_RKAIQ_ROOT}/iq_parser
            ${PICO_RKAIQ_ROOT}/iq_parser_v2)
        target_link_libraries(OHDVideoLib PRIVATE ${PICO_MPI_LIBRARY} ${PICO_RKAIQ_LIBRARY})
        target_compile_definitions(OHDVideoLib PUBLIC OPENHD_ROCKCHIP_MPP_PRESENT OPENHD_PICO_MPI_PRESENT)
        message(STATUS "Native Pico VI/VENC camera path enabled without GStreamer")
    elseif(ROCKCHIP_MPP_INCLUDE_DIR AND ROCKCHIP_MPP_LIBRARY)
        message(STATUS "Native Rockchip MPP encoder enabled")
        list(APPEND sources src/rockchip_mpp_stream.cpp)
        target_include_directories(OHDVideoLib PRIVATE ${ROCKCHIP_MPP_INCLUDE_DIR})
        target_link_libraries(OHDVideoLib PRIVATE ${ROCKCHIP_MPP_LIBRARY})
        target_compile_definitions(OHDVideoLib PUBLIC OPENHD_ROCKCHIP_MPP_PRESENT)
    else()
        if(OPENHD_MPP_ONLY OR OPENHD_REQUIRE_NATIVE_MPP)
            message(FATAL_ERROR "This build requires native Rockchip MPP headers and library")
        endif()
        message(STATUS "Native Rockchip MPP encoder unavailable; RV1126 uses GStreamer")
    endif()
    # From libcamera-apps !! begin
    find_package(PkgConfig REQUIRED)
    if(ENABLE_LIBCAMERA)
        pkg_check_modules(LIBCAMERA QUIET libcamera)
        if(LIBCAMERA_FOUND)
            message(STATUS "libcamera library found:")
            message(STATUS "    version: ${LIBCAMERA_VERSION}")
            message(STATUS "    libraries: ${LIBCAMERA_LINK_LIBRARIES}")
            message(STATUS "    include path: ${LIBCAMERA_INCLUDE_DIRS}")
        else()
            message(STATUS "LIBCAMERA features will be unavailable!")
        endif()
    else()
        message(STATUS "libcamera support disabled")
    endif()
    # From libcamera-apps !! end
    if(ENABLE_LIBCAMERA AND LIBCAMERA_FOUND)
        target_include_directories(OHDVideoLib PRIVATE ${LIBCAMERA_INCLUDE_DIRS})
        target_link_libraries(OHDVideoLib PRIVATE ${LIBCAMERA_LINK_LIBRARIES})
        target_compile_definitions(OHDVideoLib PUBLIC OPENHD_LIBCAMERA_PRESENT)
    endif()
endif ()

if (ENABLE_AIR AND ENABLE_USB_CAMERAS AND ENABLE_GSTREAMER AND NOT OPENHD_MPP_ONLY)
    # FUCKING GSTREAMER !! begin
    pkg_search_module(GST REQUIRED
            gstreamer-sdp-1.0>=1.4
            gstreamer-video-1.0>=1.4)
    # https://stackoverflow.com/questions/64078308/how-to-write-a-cmake-file-which-successfully-links-gstreamer-basic-tutorial-5
    pkg_search_module(gstreamer-sdp REQUIRED IMPORTED_TARGET gstreamer-sdp-1.0>=1.4)
    pkg_search_module(gstreamer-video REQUIRED IMPORTED_TARGET gstreamer-video-1.0>=1.4)
    target_link_libraries(OHDVideoLib PUBLIC
            PkgConfig::gstreamer-sdp
            PkgConfig::gstreamer-video)
    # FUCKING GSTREAMER !! end

    include(cmake/FindLibUSB.cmake)
    if(LIBUSB_1_FOUND)
        target_include_directories(OHDVideoLib PRIVATE ${LIBUSB_1_INCLUDE_DIRS})
        target_link_libraries(OHDVideoLib PRIVATE ${LIBUSB_1_LIBRARIES})
        target_compile_definitions(OHDVideoLib PUBLIC OPENHD_LIBUSB_PRESENT)
    else()
        message("LIBUSB not found, thermal cameras not available")
    endif ()

    include(cmake/FindV4L2.cmake)
    target_include_directories(OHDVideoLib PRIVATE ${V4L2_INCLUDE_DIR})
    target_link_libraries(OHDVideoLib PRIVATE ${V4L2_LIBRARY})
endif ()

source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${sources})
target_sources(OHDVideoLib PRIVATE ${sources})
target_include_directories(OHDVideoLib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/inc)
target_include_directories(OHDVideoLib PUBLIC ${CMAKE_CURRENT_BINARY_DIR})
target_include_directories(OHDVideoLib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/librtp/inc)

target_link_libraries(OHDVideoLib PUBLIC OHDCommonLib)

# disable compiler warning since we don't link against GCC before 4.4
target_compile_options(OHDVideoLib PRIVATE -Wno-packed-bitfield-compat)

find_package(Threads REQUIRED)
target_link_libraries(OHDVideoLib PUBLIC Threads::Threads)

add_dependencies(OHDVideoLib generate_camera_registry)

# Executables for testing manually, note that some might need to run after discovery
if(ENABLE_AIR)
    add_executable(test_video test/test_video.cpp)
    target_link_libraries(test_video OHDVideoLib)
endif()
add_executable(test_video_worker_log test/test_video_worker_log.cpp)
target_include_directories(test_video_worker_log PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/inc
        ${CMAKE_CURRENT_SOURCE_DIR}/../ohd_common/lib/spdlog/include)
target_link_libraries(test_video_worker_log PRIVATE Threads::Threads)
# Keep assertions active in Release builds too.
target_compile_options(test_video_worker_log PRIVATE -UNDEBUG)
add_executable(test_video_worker_descriptors test/test_video_worker_descriptors.cpp)
target_include_directories(test_video_worker_descriptors PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/inc)
target_link_libraries(test_video_worker_descriptors PRIVATE Threads::Threads)
add_executable(test_x21_camera_detection test/test_x21_camera_detection.cpp)
target_include_directories(test_x21_camera_detection PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/inc ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../ohd_common/inc
        ${CMAKE_CURRENT_SOURCE_DIR}/../settings/generated)
add_dependencies(test_x21_camera_detection generate_camera_registry)
add_executable(test_luckfox_camera_detection test/test_luckfox_camera_detection.cpp)
target_include_directories(test_luckfox_camera_detection PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/inc ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../ohd_common/inc
        ${CMAKE_CURRENT_SOURCE_DIR}/../settings/generated)
add_dependencies(test_luckfox_camera_detection generate_camera_registry)
target_compile_options(test_luckfox_camera_detection PRIVATE -UNDEBUG)
# rtp_eof_helper.cpp is part of OHDVideoLib only in air builds.
if(ENABLE_AIR)
    add_executable(test_rtp_nalu_bounds test/test_rtp_nalu_bounds.cpp)
    target_link_libraries(test_rtp_nalu_bounds OHDVideoLib)
    add_executable(test_rtp_stream_isolation test/test_rtp_stream_isolation.cpp)
    target_link_libraries(test_rtp_stream_isolation OHDVideoLib)
endif()
if(ENABLE_AIR AND ENABLE_USB_CAMERAS AND ENABLE_GSTREAMER AND NOT OPENHD_MPP_ONLY)
    add_executable(test_usb_output test/test_usb_output.cpp)
    target_link_libraries(test_usb_output OHDVideoLib)
endif()
if(OPENHD_GSTREAMER_AUDIO_PRESENT)
    add_executable(test_audio test/test_audio.cpp)
    target_link_libraries(test_audio OHDVideoLib PkgConfig::gstreamer)
endif()
if(ENABLE_AIR AND ENABLE_GSTREAMER AND NOT OPENHD_MPP_ONLY)
    add_executable(test_gst_camera_process test/test_gst_camera_process.cpp)
    target_link_libraries(test_gst_camera_process OHDVideoLib PkgConfig::gstreamer-app)
    target_include_directories(test_gst_camera_process PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src)
endif()
add_executable(test_matroska_recorder
        test/test_matroska_recorder.cpp
        src/matroska_recorder.cpp)
add_executable(test_rockchip_stream_utils test/test_rockchip_stream_utils.cpp)
target_link_libraries(test_rockchip_stream_utils PRIVATE Threads::Threads)
add_executable(test_ground_ae test/test_ground_ae.cpp)
add_executable(test_v4l2_camera_selection test/test_v4l2_camera_selection.cpp)
if(ENABLE_AIR)
    add_executable(test_hdmi_edid test/test_hdmi_edid.cpp)
    target_include_directories(test_hdmi_edid PRIVATE inc)
    target_link_options(test_hdmi_edid PRIVATE "-Wl,--wrap=ioctl")
endif()

target_include_directories(test_v4l2_camera_selection PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/inc)
add_executable(test_rockchip_backend_policy test/test_rockchip_backend_policy.cpp)
target_include_directories(test_rockchip_backend_policy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/inc)
target_include_directories(test_ground_ae PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/inc)
target_include_directories(test_matroska_recorder PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/inc)
target_link_libraries(test_matroska_recorder PRIVATE Threads::Threads)
add_executable(test_async_matroska_recorder test/test_async_matroska_recorder.cpp
        src/matroska_recorder.cpp)
target_include_directories(test_async_matroska_recorder PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/inc)
target_link_libraries(test_async_matroska_recorder PRIVATE Threads::Threads)
add_executable(openhd_lan_test test/openhd_lan_test.cpp)
target_link_libraries(openhd_lan_test OHDVideoLib)
if(ENABLE_AIR)
    add_executable(test_nxp_v4l2 test/test_nxp_v4l2.cpp)
    target_link_libraries(test_nxp_v4l2 OHDVideoLib)
endif()

# Independent UDP outputs for fleet relays. relay_video_output is the relay
# tool itself; test_video_output exercises raw, encoded and RTP outputs.
add_executable(test_fleet_video_lease test/test_fleet_video_lease.cpp)
target_include_directories(test_fleet_video_lease PRIVATE inc ../ohd_common/inc)
target_link_libraries(test_fleet_video_lease PRIVATE Threads::Threads)
if(ENABLE_AIR AND ENABLE_GSTREAMER AND NOT OPENHD_MPP_ONLY)
    add_executable(test_video_output test/test_video_output.cpp)
    target_link_libraries(test_video_output OHDVideoLib PkgConfig::gstreamer-app)
    add_executable(relay_video_output EXCLUDE_FROM_ALL test/relay_video_output.cpp)
    target_link_libraries(relay_video_output OHDVideoLib PkgConfig::gstreamer-app)
    add_dependencies(openhd_tests relay_video_output)
    openhd_add_test(test_video_output NAME test_video_output_raw)
    openhd_add_test(test_video_output NAME test_video_output_encoded ARGS encoded)
    openhd_add_test(test_video_output NAME test_video_output_rtp ARGS rtp)
    # All three cases use UDP port 15600; never run them in parallel.
    set_tests_properties(test_video_output_raw test_video_output_encoded test_video_output_rtp
        PROPERTIES RESOURCE_LOCK udp_15600)
endif()

# Unit tests run by `make test` (ctest -L unit)
openhd_add_test(test_fleet_video_lease)
openhd_add_test(test_async_matroska_recorder)
openhd_add_test(test_camera_bitrate_limits)
openhd_add_test(test_ground_ae)
openhd_add_test(test_luckfox_camera_detection)
openhd_add_test(test_x21_camera_detection)
openhd_add_test(test_rockchip_backend_policy)
openhd_add_test(test_rockchip_stream_utils)
openhd_add_test(test_v4l2_camera_selection)
openhd_add_test(test_video_worker_descriptors)
openhd_add_test(test_video_worker_log)
if(ENABLE_AIR)
    openhd_add_test(test_hdmi_edid)
    openhd_add_test(test_rtp_nalu_bounds)
    # Pushes about 640 MB through two packetizers at once: 0.3 s in Release,
    # 20-60 s in the Debug coverage build with atomic counters (sonar.yml).
    openhd_add_test(test_rtp_stream_isolation TIMEOUT 300)
endif()
if(ENABLE_AIR AND ENABLE_USB_CAMERAS AND ENABLE_GSTREAMER AND NOT OPENHD_MPP_ONLY)
    openhd_add_test(test_usb_output)
endif()
