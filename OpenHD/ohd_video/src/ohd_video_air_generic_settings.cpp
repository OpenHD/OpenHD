/******************************************************************************
 * OpenHD
 *
 * Licensed under the GNU General Public License (GPL) Version 3.
 *
 * This software is provided "as-is," without warranty of any kind, express or
 * implied, including but not limited to the warranties of merchantability,
 * fitness for a particular purpose, and non-infringement. For details, see the
 * full license in the LICENSE file provided with this source code.
 *
 * Non-Military Use Only:
 * This software and its associated components are explicitly intended for
 * civilian and non-military purposes. Use in any military or defense
 * applications is strictly prohibited unless explicitly and individually
 * licensed otherwise by the OpenHD Team.
 *
 * Contributors:
 * A full list of contributors can be found at the OpenHD GitHub repository:
 * https://github.com/OpenHD
 *
 * © OpenHD, All Rights Reserved.
 ******************************************************************************/

#include "ohd_video_air_generic_settings.h"

#include "luckfox_camera_detection.h"
#include "x21_camera_detection.h"

#include <stdexcept>

#include "camera.hpp"
#include "include_json.hpp"
#include "openhd_platform.h"
#include "openhd_sock.h"
#include "openhd_spdlog_include.h"
#include "openhd_util.h"
#include "x20_cam_helper.h"

extern AirCameraGenericSettings g_airCameraGenericSettings;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    AirCameraGenericSettings, switch_primary_and_secondary, auto_link_bitrate,
    dualcam_primary_video_allocated_bandwidth_perc, primary_camera_type,
    secondary_camera_type, enable_audio, audio_device,
    audio_mic_gain_percent, ip_camera_bitrate_mbits);

struct SysutilCameraOverrides {
  std::optional<int> primary;
  std::optional<int> secondary;
  std::optional<int> ip_camera_bitrate_mbits;
};

static void select_x20_camera(AirCameraGenericSettings& settings,
                              std::optional<int> provisioned) {
  const auto is_x20_type = [](int type) {
    return XCamera{type, 0, 0}.requires_x20_cedar_pipeline();
  };
  if (provisioned && is_x20_type(*provisioned) &&
      *provisioned != X_CAM_TYPE_X20_HDZERO_GENERIC) {
    settings.primary_camera_type = *provisioned;
  } else if (const auto detected = openhd::x20::detect_camera_type()) {
    settings.primary_camera_type = *detected;
  } else if (!is_x20_type(settings.primary_camera_type)) {
    settings.primary_camera_type = X_CAM_TYPE_X20_HDZERO_GENERIC;
  }
  settings.secondary_camera_type = X_CAM_TYPE_DISABLED;
}

static SysutilCameraOverrides get_sysutil_camera_overrides() {
  SysutilCameraOverrides overrides{};
  std::optional<openhd::SysutilSettings> settings_opt;
  for (int attempt = 0; attempt < 3 && !settings_opt.has_value(); ++attempt) {
    settings_opt =
        openhd::request_sysutil_settings(std::chrono::seconds(2));
  }
  if (!settings_opt.has_value()) {
    // init() persists create_default() immediately. A temporary IPC failure
    // must not permanently replace first-boot provisioning with HDMI defaults.
    throw std::runtime_error(
        "Cannot initialize camera settings: SysUtils settings unavailable");
  }

  if (settings_opt->has_camera_type &&
      is_valid_primary_cam_type(settings_opt->camera_type)) {
    overrides.primary = settings_opt->camera_type;
  }
  if (settings_opt->has_camera2_type &&
      is_valid_secondary_cam_type(settings_opt->camera2_type)) {
    overrides.secondary = settings_opt->camera2_type;
  }
  if (settings_opt->has_ip_camera_bitrate_mbits &&
      is_valid_ip_camera_bitrate_mbits(
          settings_opt->ip_camera_bitrate_mbits)) {
    overrides.ip_camera_bitrate_mbits =
        settings_opt->ip_camera_bitrate_mbits;
  }
  return overrides;
}

static const std::optional<openhd::SysutilSettings>& get_x20_provisioning() {
  static const auto settings = openhd::request_sysutil_settings();
  return settings;
}

std::optional<AirCameraGenericSettings>
AirCameraGenericSettingsHolder::impl_deserialize(
    const std::string &file_as_string) const {
  auto parsed = openhd_json_parse<AirCameraGenericSettings>(file_as_string);
  if (!parsed.has_value()) {
    return parsed;
  }
  if (OHDPlatform::instance().is_x20()) {
    // Image provisioning can select the RunCam profile even when an older
    // build already saved the generic profile to disk.
    const auto& settings = get_x20_provisioning();
    select_x20_camera(*parsed, settings && settings->has_camera_type
                                   ? std::optional<int>{settings->camera_type}
                                   : std::nullopt);
    return parsed;
  }
  if (OHDPlatform::instance().is_luckfox_pico() &&
      XCamera{parsed->primary_camera_type, 0, 0}.requires_rockchip_rv_pipeline()) {
    if (const auto sensor = openhd::luckfox::detect_sensor())
      parsed->primary_camera_type = sensor->type;
  }
  // Saved camera settings are authoritative across restarts and reboots.
  // SysUtils only seeds create_default(); never reapply provisioning values
  // over settings subsequently changed by the user.
  if (parsed.has_value() && OHDPlatform::instance().is_rpi5() &&
      parsed->primary_camera_type == X_CAM_TYPE_RPI_MMAL_HDMI_TO_CSI) {
    openhd::log::get_default()->warn(
        "Pi 5 does not support the legacy MMAL camera pipeline; manual camera "
        "selection is required");
    parsed->primary_camera_type = X_CAM_TYPE_DUMMY_SW;
  }
  if (OHDPlatform::instance().is_x21() &&
      openhd::x21::is_native_csi_type(parsed->primary_camera_type)) {
    if (const auto detected = openhd::x21::detect_camera_type())
      parsed->primary_camera_type = *detected;
  }
  return parsed;
}

std::string AirCameraGenericSettingsHolder::imp_serialize(
    const AirCameraGenericSettings &data) const {
  const nlohmann::json tmp = data;
  return tmp.dump(4);
}

static int rpi_get_default_primary_cam_type() {
  openhd::log::get_default()->debug(
      "No sysutils primary camera override, using legacy MMAL autodetection");
  return X_CAM_TYPE_RPI_MMAL_HDMI_TO_CSI;
}

AirCameraGenericSettings AirCameraGenericSettingsHolder::create_default()
    const {
  AirCameraGenericSettings ret{};
  ret.primary_camera_type = X_CAM_TYPE_DUMMY_SW;
  ret.secondary_camera_type = X_CAM_TYPE_DISABLED;

  if (OHDPlatform::instance().is_x20()) {
    const auto& settings = get_x20_provisioning();
    if (settings && settings->has_ip_camera_bitrate_mbits &&
        is_valid_ip_camera_bitrate_mbits(settings->ip_camera_bitrate_mbits)) {
      ret.ip_camera_bitrate_mbits = settings->ip_camera_bitrate_mbits;
    }
    select_x20_camera(ret, settings && settings->has_camera_type
                               ? std::optional<int>{settings->camera_type}
                               : std::nullopt);
    return ret;
  }

  const auto sysutil_overrides = get_sysutil_camera_overrides();
  if (sysutil_overrides.ip_camera_bitrate_mbits.has_value()) {
    ret.ip_camera_bitrate_mbits =
        sysutil_overrides.ip_camera_bitrate_mbits.value();
  }
  if (sysutil_overrides.primary.has_value()) {
    ret.primary_camera_type = sysutil_overrides.primary.value();
    if (OHDPlatform::instance().is_rpi5() &&
        ret.primary_camera_type == X_CAM_TYPE_RPI_MMAL_HDMI_TO_CSI) {
      openhd::log::get_default()->warn(
          "Pi 5 does not support the legacy MMAL camera pipeline; manual "
          "camera selection is required");
      ret.primary_camera_type = X_CAM_TYPE_DUMMY_SW;
    }
    openhd::log::get_default()->debug(
        "Using sysutils primary camera type: {}",
        x_cam_type_to_string(ret.primary_camera_type));
  }
  if (sysutil_overrides.secondary.has_value()) {
    ret.secondary_camera_type = sysutil_overrides.secondary.value();
    openhd::log::get_default()->debug(
        "Using sysutils secondary camera type: {}",
        x_cam_type_to_string(ret.secondary_camera_type));
  }

  if (OHDPlatform::instance().is_luckfox_pico() &&
      (!sysutil_overrides.primary ||
       XCamera{ret.primary_camera_type, 0, 0}.requires_rockchip_rv_pipeline())) {
    if (const auto sensor = openhd::luckfox::detect_sensor())
      ret.primary_camera_type = sensor->type;
    else if (!sysutil_overrides.primary)
      ret.primary_camera_type = X_CAM_TYPE_ROCKCHIP_RV110X;
    return ret;
  }

  if (sysutil_overrides.primary.has_value()) {
    return ret;
  }

  if (OHDPlatform::instance().is_rpi()) {
    if (OHDPlatform::instance().is_rpi5()) {
      openhd::log::get_default()->warn(
          "No manual camera selection for Pi 5, using dummy camera");
    } else {
      ret.primary_camera_type = rpi_get_default_primary_cam_type();
    }
  } else if (OHDPlatform::instance().is_a733()) {
    ret.primary_camera_type = X_CAM_TYPE_A733_IMX415;
  } else if ((OHDPlatform::instance().platform_type ==
              X_PLATFORM_TYPE_ROCKCHIP_RK3566_RADXA_ZERO3W) ||
             (OHDPlatform::instance().platform_type ==
              X_PLATFORM_TYPE_ROCKCHIP_RK3566_RADXA_CM3)) {
    ret.primary_camera_type = X_CAM_TYPE_ROCK_3_IMX462;
  } else if (OHDPlatform::instance().platform_type ==
             X_PLATFORM_TYPE_ROCKCHIP_RK3588_RADXA_ROCK5_A) {
    ret.primary_camera_type = X_CAM_TYPE_ROCK_5_IMX462;
  } else if (OHDPlatform::instance().platform_type ==
             X_PLATFORM_TYPE_ROCKCHIP_RK3588_RADXA_ROCK5_B) {
    ret.primary_camera_type = X_CAM_TYPE_ROCK_5_HDMI_IN;
  } else if (OHDPlatform::instance().platform_type ==
             X_PLATFORM_TYPE_OPENIPC_SIGMASTAR_UNDEFINED) {
    ret.primary_camera_type = X_CAM_TYPE_EXTERNAL;
  } else if (OHDPlatform::instance().platform_type ==
             X_PLATFORM_TYPE_NVIDIA_XAVIER) {
    ret.primary_camera_type = X_CAM_TYPE_NVIDIA_XAVIER_IMX577;
  } else if (OHDPlatform::instance().platform_type ==
             X_PLATFORM_TYPE_QUALCOMM_QRB5165) {
    ret.primary_camera_type = X_CAM_TYPE_QC_IMX577;
  } else if (OHDPlatform::instance().platform_type == X_PLATFORM_TYPE_ORQA) {
    ret.primary_camera_type = X_CAM_TYPE_ORQA_REKINDLE;
  } else if (OHDPlatform::instance().platform_type ==
             X_PLATFORM_TYPE_NXP_IMX8) {
    ret.primary_camera_type = X_CAM_TYPE_NXP_IMX8_OS08A20;
  } else if (OHDPlatform::instance().platform_type ==
             X_PLATFORM_TYPE_OPENHD_X21) {
    ret.primary_camera_type = X_CAM_TYPE_ROCKCHIP_RV1126_CSI;
    if (const auto detected = openhd::x21::detect_camera_type())
      ret.primary_camera_type = *detected;
  } else if (OHDPlatform::instance().platform_type ==
             X_PLATFORM_TYPE_LUCKFOX_AURA) {
    ret.primary_camera_type = X_CAM_TYPE_LUCKFOX_AURA_IMX662;
  }

  return ret;
}
