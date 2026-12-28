#include "camera.hpp"
#include <cassert>

int main() {
  XCamera camera{};
  camera.index = 0;
  camera.camera_type = X_CAM_TYPE_RPI_LIBCAMERA_RPIF_V3_IMX708;
  assert(camera.get_max_video_bitrate_kbits(X_PLATFORM_TYPE_RPI_4) == 25000);
  assert(camera.allocation_limit_kbits(X_PLATFORM_TYPE_RPI_4, true) == 25000);
  assert(camera.get_max_video_bitrate_kbits(X_PLATFORM_TYPE_RPI_CM4) == 25000);
  assert(camera.get_max_video_bitrate_kbits(X_PLATFORM_TYPE_RPI_5) == 30000);
  camera.index = 1;
  camera.camera_type = X_CAM_TYPE_USB_INFIRAY_T2;
  assert(camera.get_max_video_bitrate_kbits(X_PLATFORM_TYPE_RPI_4) == 50000);
  constexpr auto zero3w = X_PLATFORM_TYPE_ROCKCHIP_RK3566_RADXA_ZERO3W;
  for (const int type : {X_CAM_TYPE_ROCK_3_HDMI_IN, X_CAM_TYPE_ROCK_3_OV5647,
                         X_CAM_TYPE_ROCK_3_IMX219, X_CAM_TYPE_ROCK_3_IMX708,
                         X_CAM_TYPE_ROCK_3_IMX462, X_CAM_TYPE_ROCK_3_IMX519,
                         X_CAM_TYPE_ROCK_3_OHD_Jaguar, X_CAM_TYPE_ROCK_3_VEYE,
                         X_CAM_TYPE_ZERO3W_IMX415}) {
    camera.camera_type = type;
    assert(camera.uses_zero3w_native_mpp(zero3w));
    assert(camera.get_max_video_bitrate_kbits(zero3w) == 25000);
    assert(camera.allocation_limit_kbits(zero3w, false) == 25000);
    assert(camera.allocation_limit_kbits(zero3w, true) == 40000);
    assert(!camera.uses_zero3w_native_mpp(X_PLATFORM_TYPE_ROCKCHIP_RK3566_RADXA_CM3));
  }
  const auto imx415_mode = camera.get_default_resolution_fps();
  assert(imx415_mode.width_px == 1920 && imx415_mode.height_px == 1080 &&
         imx415_mode.fps == 30);
  for (const int type : {X_CAM_TYPE_ROCK_3_IMX577, X_CAM_TYPE_ROCK_3_AR0234}) {
    camera.camera_type = type;
    assert(camera.uses_zero3w_native_mpp(zero3w));
    assert(is_rock_csi_camera(type));
    assert(camera.uses_rk356x_native_csi(X_PLATFORM_TYPE_ROCKCHIP_RK3568_RADXA_ROCK3));
    assert(!camera.uses_rk356x_native_csi(X_PLATFORM_TYPE_ROCKCHIP_RK3566_RADXA_CM3));
    const auto mode = camera.get_default_resolution_fps();
    assert(mode.width_px == 1920 && mode.height_px == 1080);
    assert(mode.fps == (type == X_CAM_TYPE_ROCK_3_IMX577 ? 30 : 60));
  }
  camera.camera_type = X_CAM_TYPE_USB_GENERIC;
  assert(is_usb_camera(camera.camera_type));
  assert(is_valid_primary_cam_type(camera.camera_type));
  assert(is_valid_secondary_cam_type(camera.camera_type));
  assert(!camera.uses_zero3w_native_mpp(zero3w));
  camera.camera_type = X_CAM_TYPE_EXTERNAL_IP;
  assert(!camera.uses_zero3w_native_mpp(zero3w));
  camera.camera_type = X_CAM_TYPE_LUCKFOX_AURA_IMX662;
  assert(camera.get_max_video_bitrate_kbits(X_PLATFORM_TYPE_RPI_4) == 25000);
}
