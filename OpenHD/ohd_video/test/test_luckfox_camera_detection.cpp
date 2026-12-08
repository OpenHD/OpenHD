#include "luckfox_camera_detection.h"

#include <cassert>
#include <cstdlib>

int main() {
  char temporary[] = "/tmp/openhd-luckfox-camera-XXXXXX";
  const auto* directory = mkdtemp(temporary);
  if (!directory) return 1;
  const std::filesystem::path root(directory);
  const auto add_device = [&](const char* node, const char* name) {
    std::filesystem::create_directories(root / node);
    std::ofstream(root / node / "name") << name << '\n';
  };

  using openhd::luckfox::detect_sensor;
  assert(!detect_sensor(root / "absent"));
  add_device("video0", "m00_b_sc3336 4-0030");
  add_device("v4l-subdev1", "rockchip-mipi-csi2");
  add_device("v4l-subdev2", "m00_b_sc3336p 4-0030");
  assert(!detect_sensor(root));

  add_device("v4l-subdev35", "m00_b_sc3336 4-0030");
  const auto sc3336 = detect_sensor(root);
  assert(sc3336 && sc3336->type == X_CAM_TYPE_LUCKFOX_SC3336);
  assert(sc3336->device == "/dev/v4l-subdev35");

  add_device("v4l-subdev4", "m00_b_mis5001 3-0031");
  assert(!detect_sensor(root));
  std::filesystem::remove_all(root / "v4l-subdev35");
  const auto mis5001 = detect_sensor(root);
  assert(mis5001 && mis5001->type == X_CAM_TYPE_ROCKCHIP_RV110X);
  assert(mis5001->device == "/dev/v4l-subdev4");

  std::filesystem::remove_all(root);
}
