#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "config_paths.h"
#include "include_json.hpp"
#include "ohd_video_air.h"

int main(int argc, char** argv) {
  if (argc != 2) return 1;
  const auto sandbox = std::filesystem::path(argv[1]).parent_path();
  if (!std::filesystem::equivalent(sandbox, openhd::SETTINGS_BASE_PATH)) {
    throw std::runtime_error("Run the camera test in an isolated settings mount");
  }
  const std::string recording_path = std::string(argv[1]) + "/";
  setVideoPath(recording_path.c_str());

  XCamera csi{};
  csi.camera_type = X_CAM_TYPE_ROCKCHIP_RV1126_CSI;
  XCamera test_source{};
  test_source.camera_type = X_CAM_TYPE_ROCKCHIP_RV1126_TEST;
  XCamera dummy{};
  for (const auto& camera : {csi, test_source, dummy}) {
    CameraHolder holder(camera, true);
    for (const auto& emergency : {nlohmann::json(), nlohmann::json("true"),
                                  nlohmann::json(false), nlohmann::json(true)}) {
      nlohmann::json saved = {{"rockchip_impl", ROCKCHIP_IMPL_GSTREAMER}};
      if (!emergency.is_null()) saved["rockchip_emergency_gstreamer"] = emergency;
      const bool rv1126 = camera.camera_type != dummy.camera_type;
      const bool opted_in = rv1126 && emergency == true;
      const int backend = rv1126 && !opted_in ? ROCKCHIP_IMPL_NATIVE_MPP
                                             : ROCKCHIP_IMPL_GSTREAMER;
      if (!holder.apply_settings_snapshot(saved.dump()) ||
          holder.get_settings().rockchip_impl != backend ||
          holder.get_settings().rockchip_emergency_gstreamer != opted_in ||
          nlohmann::json::parse(holder.settings_snapshot())
                  .contains("rockchip_emergency_gstreamer") != opted_in) {
        throw std::runtime_error("Incorrect RV1126 settings migration");
      }
    }
  }

  // The host build has GStreamer but no Rockchip encoder. Verify the camera
  // setup rejects a missing native backend and honors the explicit override.
  const auto settings_dir = std::filesystem::path(openhd::get_video_settings_directory());
  std::filesystem::create_directories(settings_dir);
  // A saved general profile lets this host test start without a SysUtils daemon.
  std::ofstream(settings_dir / "air_camera_generic.json") << "{}\n";
  for (const auto& camera : {csi, test_source, dummy}) {
    for (bool emergency : {false, true}) {
      {
        CameraHolder settings(camera);
        auto& profile = settings.unsafe_get_settings();
        profile.enable_streaming = false;
        profile.rockchip_impl = emergency ? ROCKCHIP_IMPL_GSTREAMER
                                          : ROCKCHIP_IMPL_NATIVE_MPP;
        profile.rockchip_emergency_gstreamer = emergency;
        settings.persist(false);
      }
      OHDVideoAir air({camera}, nullptr, true);
      const bool has_stream = air.get_all_camera_settings()[0].size() > 1;
      if (has_stream != (emergency || camera.camera_type == dummy.camera_type)) {
        throw std::runtime_error("Incorrect camera backend on the host build");
      }
    }
  }
}
