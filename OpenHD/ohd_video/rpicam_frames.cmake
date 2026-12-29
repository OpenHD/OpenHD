find_path(RPICAM_INCLUDE_DIR core/rpicam_encoder.hpp PATH_SUFFIXES rpicam-apps)
find_library(RPICAM_APP NAMES rpicam_app.so rpicam_app)
if(NOT RPICAM_INCLUDE_DIR OR NOT RPICAM_APP)
    return()
endif()
# Stock rpicam lacks the OpenHD live bitrate control.
file(STRINGS "${RPICAM_INCLUDE_DIR}/core/rpicam_encoder.hpp"
        RPICAM_BITRATE_API REGEX "bool SetBitrate")
if(NOT RPICAM_BITRATE_API)
    return()
endif()

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
pkg_check_modules(RPICAM_CAMERA REQUIRED IMPORTED_TARGET libcamera)
find_package(Boost REQUIRED COMPONENTS program_options)
add_executable(openhd-rpicam-frames src/rpicam_frames.cpp)
target_compile_features(openhd-rpicam-frames PRIVATE cxx_std_17)
target_include_directories(openhd-rpicam-frames PRIVATE ${RPICAM_INCLUDE_DIR})
target_link_libraries(openhd-rpicam-frames PRIVATE ${RPICAM_APP}
        Boost::program_options PkgConfig::RPICAM_CAMERA Threads::Threads atomic)
target_compile_definitions(OHDVideoLib PRIVATE
        OPENHD_RPICAM_FRAMES="${CMAKE_INSTALL_FULL_BINDIR}/openhd-rpicam-frames")
add_dependencies(OHDVideoLib openhd-rpicam-frames)
