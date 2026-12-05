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

#ifndef OPENHD_X20_CAM_HELPER_H
#define OPENHD_X20_CAM_HELPER_H

#include <array>
#include <chrono>
#include <sstream>
#include <thread>

#include "camera_settings.hpp"
#include "openhd_spdlog.h"
#include "openhd_util.h"

namespace openhd::x20 {
inline void apply_x20_runcam_iq_settings(int camera_type,
                                         const CameraSettings& settings) {
  const char* address;
  switch (camera_type) {
    case X_CAM_TYPE_X20_HDZERO_RUNCAM_V1: address = "0x21"; break;
    case X_CAM_TYPE_X20_HDZERO_RUNCAM_V2: address = "0x22"; break;
    case X_CAM_TYPE_X20_HDZERO_RUNCAM_NANO_90: address = "0x23"; break;
    case X_CAM_TYPE_X20_HDZERO_RUNCAM_V3: address = "0x24"; break;
    default: return;
  }
  const auto write_register = [address](const char* payload) {
    OHDUtil::run_command(std::string("i2cset -y 0 ") + address + " 0x12 " +
                             payload + " i", {});
  };
  // Keep the register payloads used by the original RunCam controls.
  constexpr std::array<const char*, 3> flip_payloads{
      "0x00 0x00 0x40 0x00 0x2a 0xff 0xa9",
      "0x00 0x00 0x40 0x00 0x26 0xff 0xa9",
      "0x00 0x00 0x40 0x00 0x2e 0xff 0xa9"};
  const int flip = settings.openhd_flip;
  if (flip >= 1 && flip <= static_cast<int>(flip_payloads.size())) {
    write_register(flip_payloads[flip - 1]);
  }
  if (settings.openhd_contrast > OPENHD_CONTRAST_DEFAULT) {
    write_register("0x00 0x03 0x8c 0x46 0x48 0x4a 0x4c");
  }
  if (settings.openhd_saturation > OPENHD_SATURATION_DEFAULT) {
    write_register("0x00 0x03 0xa4 0x24 0x28 0x2c 0x30");
  }
}

inline std::optional<int> camera_type_from_i2c_scan(const std::string& output) {
  std::istringstream lines(output);
  for (std::string line; std::getline(lines, line);) {
    std::istringstream row(line);
    std::string token;
    if (!(row >> token) || token != "20:") continue;
    bool v1 = false;
    bool v2 = false;
    bool nano = false;
    while (row >> token) {
      if (token == "24") return X_CAM_TYPE_X20_HDZERO_RUNCAM_V3;
      v1 |= token == "21";
      v2 |= token == "22";
      nano |= token == "23";
    }
    if (v1) return X_CAM_TYPE_X20_HDZERO_RUNCAM_V1;
    if (v2) return X_CAM_TYPE_X20_HDZERO_RUNCAM_V2;
    if (nano) return X_CAM_TYPE_X20_HDZERO_RUNCAM_NANO_90;
  }
  return std::nullopt;
}

inline std::optional<int> detect_camera_type() {
  // All settings holders in this process must see the same camera. Retry
  // briefly during boot while the camera powers up.
  static const auto detected = []() -> std::optional<int> {
    for (int attempt = 0; attempt < 4; ++attempt) {
      const auto scan = OHDUtil::run_command_out("i2cdetect -y 0 0x21 0x24");
      if (scan) {
        if (const auto camera = camera_type_from_i2c_scan(*scan)) return camera;
      }
      if (attempt < 3) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    return std::nullopt;
  }();
  return detected;
}

}  // namespace openhd::x20

#endif  // OPENHD_X20_CAM_HELPER_H
