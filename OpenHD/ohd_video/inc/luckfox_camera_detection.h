#pragma once

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "camera_registry_generated.h"

namespace openhd::luckfox {
struct Sensor {
  int type;
  std::string device;
};

// Luckfox exposes one CSI sensor. Match the Rockchip sensor entity name,
// independent of which subdevice number or I2C bus the kernel assigned it.
inline std::optional<Sensor> detect_sensor(
    const std::filesystem::path& root = "/sys/class/video4linux") {
  std::error_code error;
  std::optional<Sensor> sensor;
  for (std::filesystem::directory_iterator it(root, error), end;
       !error && it != end; it.increment(error)) {
    const auto node = it->path().filename().string();
    if (node.rfind("v4l-subdev", 0) != 0) continue;
    std::ifstream input(it->path() / "name");
    std::string name;
    std::getline(input, name);
    int type;
    if (name.find("_sc3336 ") != std::string::npos)
      type = X_CAM_TYPE_LUCKFOX_SC3336;
    else if (name.find("_mis5001 ") != std::string::npos)
      type = X_CAM_TYPE_ROCKCHIP_RV110X;
    else
      continue;
    if (sensor) return std::nullopt;
    sensor = Sensor{type, "/dev/" + node};
  }
  return error ? std::nullopt : sensor;
}
}  // namespace openhd::luckfox
