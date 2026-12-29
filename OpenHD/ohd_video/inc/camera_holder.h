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

#ifndef OPENHD_OPENHD_OHD_VIDEO_INC_CAMERA_HOLDER_H_
#define OPENHD_OPENHD_OHD_VIDEO_INC_CAMERA_HOLDER_H_

#include <spdlog/spdlog.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <sstream>

#include "camera.hpp"
#include "arducam_modes.hpp"
#include "camera_settings.hpp"
#include "rk_camera_modes.hpp"
#include "openhd_action_handler.h"
#include "openhd_bitrate.h"
#include "openhd_plugin_manager.h"
#include "openhd_settings_directories.h"
#include "openhd_settings_imp.h"
#include "openhd_settings_persistent.h"
#include "openhd_util.h"
#include "openhd_sock.h"
#include "thermal_controls.h"
#include "veye_gx_controls.hpp"
#include "v4l2_camera_selection.h"

// Holds the immutable (camera) and mutable (camera_settings) information about
// a camera. Changes in the camera
// settings are propagated through this class.
class CameraHolder :
    // persistence via JSON
    public openhd::PersistentSettings<CameraSettings> {
 public:
  static constexpr auto zero3w_imx519_media_helper =
      "/usr/local/libexec/openhd-zero3w-imx519-media";
  static constexpr auto zero3w_imx290_media_helper =
      "/usr/local/libexec/openhd-zero3w-imx290-media";
  static constexpr auto rk356x_imx477_media_helper =
      "/usr/local/libexec/openhd-rk356x-imx477-media";

  explicit CameraHolder(XCamera camera, bool in_memory = false)
      : m_camera(std::move(camera)),
        openhd::PersistentSettings<CameraSettings>(
            openhd::get_video_settings_directory()) {
    if (in_memory) {
      init_in_memory(create_default());
      return;
    }
    // read previous settings or create default ones
    init();
    if (m_camera.camera_type == X_CAM_TYPE_RPI_V4L2_VEYE_GX_IMX662) {
      restore_gx_isp_controls();
      // Read the ISP before capture/telemetry threads start. Its two-step
      // register reads must not overlap the kernel's frame-rate setup.
      for (const auto& control : veye_gx::controls) {
        const auto current = veye_gx::read(control);
        if (current) gx_isp_values[control.id] = *current;
      }
    }
    if (has_rk_camera_modes()) {
      auto& settings = unsafe_get_settings();
      const auto& f = settings.streamed_video_format;
      // Migrate older crop settings without switching the user's resolution.
      const int inferred = f.width == 1280 && f.height == 720 ? 1 : 0;
      if (!rk_camera_modes::contains(rk_camera_modes::register_driver_present(),
                                     settings.rk_readout_mode, f.width,f.height,f.framerate)) {
        if (rk_camera_modes::contains(rk_camera_modes::register_driver_present(),
                                     inferred,f.width,f.height,f.framerate)) {
          settings.rk_readout_mode = inferred;
        } else {
          settings.rk_readout_mode = 0;
          settings.streamed_video_format.width = 1920;
          settings.streamed_video_format.height = 1080;
          settings.streamed_video_format.framerate = 30;
        }
        persist(false);
      }
    }
    if (get_settings().arducam_hdr && !has_arducam_hdr()) {
      unsafe_get_settings().arducam_hdr = 0;
      persist(false);
    }
    // Keep persisted formats and CamInfo in sync with fixed CSI capture modes.
    if (m_camera.requires_x20_cedar_pipeline() ||
        m_camera.camera_type == X_CAM_TYPE_ORQA_HORNET ||
        m_camera.camera_type == X_CAM_TYPE_ORQA_REKINDLE ||
        m_camera.is_rock3_radxa_sensor() ||
        m_camera.camera_type == X_CAM_TYPE_ZERO3W_IMX415) {
      const auto native_format = m_camera.get_default_resolution_fps();
      auto& configured_format = unsafe_get_settings().streamed_video_format;
      if (configured_format.width != native_format.width_px ||
          configured_format.height != native_format.height_px ||
          configured_format.framerate != native_format.fps) {
        configured_format.width = native_format.width_px;
        configured_format.height = native_format.height_px;
        configured_format.framerate = native_format.fps;
        persist(false);
      }
    }
  }
  [[nodiscard]] const XCamera& get_camera() const { return m_camera; }
  static constexpr int scale_heights[] = {0, 360, 480, 540, 720, 1080, 1440};
  static bool valid_scale(int height) {
    return std::find(std::begin(scale_heights), std::end(scale_heights), height) != std::end(scale_heights);
  }
  bool uses_hdmi_isp_scale() const {
    return m_camera.camera_type == X_CAM_TYPE_ROCK_3_HDMI_IN ||
           m_camera.camera_type == X_CAM_TYPE_ROCK_3_HDMI_IN_4LANE;
  }
  bool supports_video_scale() const;
  bool supports_video_scale_height(int height, const VideoFormat& input) const {
    const bool auto_usb = m_camera.camera_type == X_CAM_TYPE_USB_GENERIC &&
                          (input.width == 0 || input.height == 0);
    return height == 0 ||
           (supports_video_scale() && valid_scale(height) &&
            (uses_hdmi_isp_scale() || (auto_usb && height <= 540) ||
             (input.width > 0 && height <= input.height)));
  }
  VideoFormat output_format() const {
    const auto& settings = get_settings();
    const auto& input = settings.streamed_video_format;
    const bool auto_usb = m_camera.camera_type == X_CAM_TYPE_USB_GENERIC &&
                          (input.width == 0 || input.height == 0);
    return supports_video_scale_height(settings.video_scale, input)
               ? scaled_video_format(input, settings.video_scale,
                                     uses_hdmi_isp_scale() || auto_usb)
               : input;
  }
  // Workers receive snapshots from the parent's parameter service. They must
  // not race that service by persisting their private copy of the settings.
  std::string settings_snapshot() const { return imp_serialize(get_settings()); }
  bool apply_settings_snapshot(const std::string& snapshot) {
    const auto settings = impl_deserialize(snapshot);
    if (!settings) return false;
    unsafe_get_settings() = *settings;
    return true;
  }
  std::map<std::string, int> gx_isp_values;
  void restore_gx_isp_controls() {
    // Apply after configuring frame rate: firmware can reject a shutter longer
    // than its current frame period when powering up at the default 60 fps.
    if (m_camera.camera_type != X_CAM_TYPE_RPI_V4L2_VEYE_GX_IMX662) return;
    const auto capture_device = openhd::v4l2::find_veye_capture_device();
    if (!capture_device) {
      spdlog::warn("Cannot restore GX controls: no unique Unicam capture device");
      return;
    }
    std::lock_guard<std::mutex> lock(veye_gx::mutex);
    const auto fps = get_settings().streamed_video_format.framerate;
    if (OHDUtil::run_command("v4l2-ctl", {"-d", *capture_device,
            "--set-ctrl=frame_rate=" + std::to_string(fps)}) != 0) {
      spdlog::warn("Cannot set GX frame rate to {}", fps);
    }
    veye_gx::Device device;
    for (const auto& control : veye_gx::controls) {
      const auto saved = get_settings().veye_gx_isp.find(control.id);
      if (saved != get_settings().veye_gx_isp.end() &&
          (saved->second < control.min || saved->second > control.max ||
           !device.write(control.reg, saved->second))) {
        spdlog::warn("Cannot restore GX ISP control {}", control.id);
      }
    }
  }
  using VIDEO_BITRATE_CHANGED_CALLBACK = std::function<void(int bitrate_kbits)>;
  using VIDEO_QP_CHANGED_CALLBACK = std::function<void(int qp_min, int qp_max)>;
  using VIDEO_RECORDING_CHANGED_CALLBACK = std::function<void()>;
  using VIDEO_DEBUG_CHANGED_CALLBACK = std::function<void()>;
  using VIDEO_FORCE_KEYFRAME_CALLBACK = std::function<void()>;
  using VIDEO_ORIENTATION_CALLBACK = std::function<void(int, int)>;
  void register_video_bitrate_listener(VIDEO_BITRATE_CHANGED_CALLBACK cb) {
    m_video_bitrate_changed_callback = std::move(cb);
  }
  void register_video_qp_listener(VIDEO_QP_CHANGED_CALLBACK cb) {
    m_video_qp_changed_callback = std::move(cb);
  }
  void register_video_recording_listener(VIDEO_RECORDING_CHANGED_CALLBACK cb) {
    m_video_recording_changed_callback = std::move(cb);
  }
  void register_video_debug_listener(VIDEO_DEBUG_CHANGED_CALLBACK cb) {
    m_video_debug_changed_callback = std::move(cb);
  }
  void register_video_force_keyframe_listener(VIDEO_FORCE_KEYFRAME_CALLBACK cb) {
    m_video_force_keyframe_callback = std::move(cb);
  }
  void register_video_orientation_listener(VIDEO_ORIENTATION_CALLBACK cb) {
    m_video_orientation_callback = std::move(cb);
  }
  void register_video_scale_listener(std::function<void()> cb) {
    m_video_scale_changed = std::move(cb);
  }
  void register_video_detection_listener(std::function<void(int)> cb) {
    m_video_detection_callback = std::move(cb);
  }
  // Settings hacky begin
  std::vector<openhd::Setting> get_all_settings();
  bool set_enable_streaming(int enable) {
    if (!openhd::validate_yes_or_no(enable)) return false;
    unsafe_get_settings().enable_streaming = static_cast<bool>(enable);
    persist();
    return true;
  }
  bool set_ip_camera_pipeline(const std::string& pipeline) {
    // MAVLink PARAM_EXT_VALUE has a 128-byte payload. Keep one byte available
    // for a terminator so every MAVLink implementation can handle the value.
    if (pipeline.size() > 127 || pipeline.find('\n') != std::string::npos ||
        pipeline.find('\r') != std::string::npos) {
      return false;
    }
    unsafe_get_settings().ip_camera_pipeline = pipeline;
    persist();
    return true;
  }
  bool set_ip_camera_address(const std::string& address) {
    if (!OHDUtil::is_valid_ip(address)) return false;
    unsafe_get_settings().ip_camera_address = address;
    persist();
    notify_plugin_video_settings_changed();
    return true;
  }
  bool has_arducam_hdr() const {
    return m_camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY &&
        get_settings().rockchip_impl == ROCKCHIP_IMPL_NATIVE_MPP &&
        arducam_modes::hdr_supported();
  }
  bool set_arducam_hdr(int value) {
    if ((value != 0 && value != 1) || !has_arducam_hdr()) return false;
    if (value == get_settings().arducam_hdr) return true;
    const auto ae = get_settings().arducam_isp.find("ISP_AE_MODE");
    if (value && (ae == get_settings().arducam_isp.end() || ae->second == 0))
      return false;
    auto& s = unsafe_get_settings();
    s.arducam_hdr = value;
    if (value) {
      if (!arducam_modes::hdr_format(s.streamed_video_format.width,
                                    s.streamed_video_format.height, 30)) {
        s.streamed_video_format.width = 1280;
        s.streamed_video_format.height = 720;
      }
      s.streamed_video_format.framerate = 30;
    }
    persist();
    notify_plugin_video_settings_changed();
    return true;
  }
  bool has_rk_camera_modes() const {
    return (OHDPlatform::instance().is_x21() || OHDPlatform::instance().is_luckfox_aura()) &&
        m_camera.requires_rockchip1126_mpp_csi_pipeline() &&
        get_settings().rockchip_impl == ROCKCHIP_IMPL_NATIVE_MPP &&
        rk_camera_modes::sensor_present();
  }
  bool set_rk_readout_mode(int value) {
    if (!has_rk_camera_modes() || value < 0 || value > 2 || (value == 2 && !rk_camera_modes::register_driver_present())) return false;
    if (value == get_settings().rk_readout_mode) return true;
    auto& settings = unsafe_get_settings();
    settings.rk_readout_mode = value;
    settings.streamed_video_format.width = value == 1 ? 1280 : 1920;
    settings.streamed_video_format.height = value == 1 ? 720 : 1080;
    settings.streamed_video_format.framerate = value == 1 ? 60 : 30;
    persist();
    notify_plugin_video_settings_changed();
    return true;
  }
  // it is only possible to validate setting the video width,height and fps
  // if we do them together
  bool set_video_width_height_framerate(int width, int height, int framerate) {
    if (m_camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY &&
        get_settings().arducam_hdr &&
        !arducam_modes::hdr_format(width, height, framerate)) return false;
    if (has_rk_camera_modes() && !rk_camera_modes::contains(
        rk_camera_modes::register_driver_present(), get_settings().rk_readout_mode,
        width,height,framerate)) return false;
    if (!openhd::validate_video_width_height_fps(width, height, framerate)) {
      return false;
    }
    if (m_camera.camera_type == X_CAM_TYPE_ROCK_3_IMX462_PIVARIETY ||
        m_camera.is_rock3_radxa_sensor() ||
        m_camera.camera_type == X_CAM_TYPE_ZERO3W_IMX415) {
      const auto mode = m_camera.get_default_resolution_fps();
      if (width != mode.width_px || height != mode.height_px ||
          framerate != mode.fps) {
        return false;
      }
    }
    const bool zero3w_imx519 = OHDPlatform::instance().is_zero3w() &&
        m_camera.camera_type == X_CAM_TYPE_ROCK_3_IMX519;
    const bool zero3w_imx290 = OHDPlatform::instance().is_zero3w() &&
        m_camera.camera_type == X_CAM_TYPE_ROCK_3_IMX462 &&
        std::filesystem::exists(zero3w_imx290_media_helper);
    const bool rk356x_imx477 = m_camera.camera_type == X_CAM_TYPE_ROCK_3_IMX477;
    if (zero3w_imx519 || zero3w_imx290 || rk356x_imx477 ||
        m_camera.camera_type == X_CAM_TYPE_LUCKFOX_SC3336) {
      const auto supported = m_camera.get_supported_resolutions();
      if (std::none_of(supported.begin(), supported.end(), [&](const auto& mode) {
            return mode.width_px == width && mode.height_px == height &&
                   mode.fps == framerate;
          })) {
        return false;
      }
    }
    if (m_camera.camera_type == X_CAM_TYPE_ORQA_HORNET ||
        m_camera.camera_type == X_CAM_TYPE_ORQA_REKINDLE) {
      const auto native_format = m_camera.get_default_resolution_fps();
      if (width != native_format.width_px ||
          height != native_format.height_px ||
          framerate != native_format.fps) {
        return false;
      }
    }
    const auto& current = get_settings().streamed_video_format;
    if (OHDPlatform::instance().is_zero3w() &&
        current.width == width && current.height == height &&
        current.framerate == framerate) return true;
    unsafe_get_settings().streamed_video_format.width = width;
    unsafe_get_settings().streamed_video_format.height = height;
    unsafe_get_settings().streamed_video_format.framerate = framerate;
    if (m_camera.requires_rpi_libcamera_pipeline()) {
      // A normal output-format change returns capture selection to automatic.
      // Advanced users can explicitly override SENSOR_MODE afterwards.
      unsafe_get_settings().rpi_libcamera_sensor_mode =
          VideoFormat{VideoCodec::H264, 0, 0, 0};
    }
    persist();
    notify_plugin_video_settings_changed();
    return true;
  }
  bool set_video_codec(int codec) {
    if (!openhd::validate_video_codec(codec)) {
      return false;
    }
    unsafe_get_settings().streamed_video_format.videoCodec =
        video_codec_from_int(codec);
    persist();
    notify_plugin_video_settings_changed();
    return true;
  }
  bool set_video_bitrate(int bitrate_mbits) {
    if (!openhd::validate_bitrate_mbits(bitrate_mbits)) {
      return false;
    }
    const auto previous_kbits = get_settings().h26x_bitrate_kbits;
    const auto requested_kbits =
        openhd::mbits_to_kbits_per_second(bitrate_mbits);
    unsafe_get_settings().h26x_bitrate_kbits =
        clamp_video_bitrate_kbits(requested_kbits);
    if (requested_kbits != unsafe_get_settings().h26x_bitrate_kbits) {
      openhd::log::get_default()->warn(
          "Camera{} bitrate request {} kbit/s limited to platform/camera "
          "maximum "
          "{} kbit/s",
          m_camera.index, requested_kbits,
          get_max_video_bitrate_kbits());
    }
    openhd::log::get_default()->debug(
        "Camera{} BITRATE_MBITS request:{} old_kbits:{} new_kbits:{}",
        m_camera.index, bitrate_mbits, previous_kbits,
        unsafe_get_settings().h26x_bitrate_kbits);
    persist(false);
    if (m_video_bitrate_changed_callback &&
        unsafe_get_settings().h26x_bitrate_kbits != previous_kbits) {
      m_video_bitrate_changed_callback(
          unsafe_get_settings().h26x_bitrate_kbits);
    }
    if (unsafe_get_settings().h26x_bitrate_kbits != previous_kbits) {
      notify_plugin_video_settings_changed();
    }
    return true;
  }
  void notify_plugin_video_settings_changed() const {
    const auto& settings = get_settings();
    const auto& format = settings.streamed_video_format;
    const openhd_plugin_video_settings_event event{
        sizeof(openhd_plugin_video_settings_event),
        static_cast<uint32_t>(m_camera.index),
        m_camera.camera_type,
        settings.h26x_bitrate_kbits,
        static_cast<int32_t>(format.videoCodec),
        static_cast<uint16_t>(format.width),
        static_cast<uint16_t>(format.height),
        static_cast<uint16_t>(format.framerate),
        settings.ip_camera_address.c_str()};
    openhd::PluginManager::instance().notify_video_settings_changed(event);
  }
  void notify_plugin_video_bitrate_changed(int bitrate_kbits) const {
    const auto& settings = get_settings();
    const auto& format = settings.streamed_video_format;
    const openhd_plugin_video_bitrate_event event{
        sizeof(openhd_plugin_video_bitrate_event),
        static_cast<uint32_t>(m_camera.index),
        m_camera.camera_type,
        bitrate_kbits,
        static_cast<int32_t>(format.videoCodec),
        static_cast<uint16_t>(format.width),
        static_cast<uint16_t>(format.height),
        settings.ip_camera_address.c_str()};
    openhd::PluginManager::instance().notify_video_bitrate_changed(event);
  }
  [[nodiscard]] int get_max_video_bitrate_kbits() const {
    return m_camera.get_max_video_bitrate_kbits(
        OHDPlatform::instance().platform_type);
  }
  [[nodiscard]] int allocation_limit_kbits(bool wave_auto) const {
    return m_camera.allocation_limit_kbits(OHDPlatform::instance().platform_type,
                                           wave_auto);
  }
  [[nodiscard]] int clamp_video_bitrate_kbits(int bitrate_kbits) const {
    return std::clamp(bitrate_kbits, 1000,
                      get_max_video_bitrate_kbits());
  }
  bool set_qp_min(int value) {
    if (!openhd::validate_h26x_qp(value)) {
      return false;
    }
    if (value > get_settings().qp_max) {
      openhd::log::get_default()->warn(
          "Invalid Camera{} QP_MIN {}, current QP_MAX is {}", m_camera.index,
          value, get_settings().qp_max);
      return false;
    }
    const auto previous_qp_min = get_settings().qp_min;
    unsafe_get_settings().qp_min = value;
    openhd::log::get_default()->debug(
        "Camera{} QP_MIN request:{} old:{} new:{}", m_camera.index, value,
        previous_qp_min, unsafe_get_settings().qp_min);
    persist(false);
    if (m_video_qp_changed_callback &&
        unsafe_get_settings().qp_min != previous_qp_min) {
      m_video_qp_changed_callback(unsafe_get_settings().qp_min,
                                  unsafe_get_settings().qp_max);
    }
    return true;
  }
  bool set_qp_max(int value) {
    if (!openhd::validate_h26x_qp(value)) {
      return false;
    }
    if (value < get_settings().qp_min) {
      openhd::log::get_default()->warn(
          "Invalid Camera{} QP_MAX {}, current QP_MIN is {}", m_camera.index,
          value, get_settings().qp_min);
      return false;
    }
    const auto previous_qp_max = get_settings().qp_max;
    unsafe_get_settings().qp_max = value;
    openhd::log::get_default()->debug(
        "Camera{} QP_MAX request:{} old:{} new:{}", m_camera.index, value,
        previous_qp_max, unsafe_get_settings().qp_max);
    persist(false);
    if (m_video_qp_changed_callback &&
        unsafe_get_settings().qp_max != previous_qp_max) {
      m_video_qp_changed_callback(unsafe_get_settings().qp_min,
                                  unsafe_get_settings().qp_max);
    }
    return true;
  }
  bool set_qp_pid_enable(int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    unsafe_get_settings().qp_pid_enable = static_cast<bool>(value);
    openhd::log::get_default()->debug("Camera{} QP_PID_ENABLE request:{}",
                                      m_camera.index, value);
    persist(false);
    return true;
  }
  bool set_rk_bitrate_pid_enable(int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    unsafe_get_settings().rk_bitrate_pid_enable = static_cast<bool>(value);
    openhd::log::get_default()->debug("Camera{} RK_BITRATE_PID request:{}",
                                      m_camera.index, value);
    persist(false);
    return true;
  }
  bool set_mpp_center_roi_enable(int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    if (get_settings().mpp_center_roi_enable == (value != 0)) return true;
    unsafe_get_settings().mpp_center_roi_enable = value != 0;
    persist();
    return true;
  }
  bool set_mpp_intra_refresh_enable(int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    if (!value && uses_continuous_refresh_policy(get_settings().rockchip_impl))
      return false;
    if (get_settings().mpp_intra_refresh_enable == (value != 0)) return true;
    unsafe_get_settings().mpp_intra_refresh_enable = value != 0;
    persist();
    return true;
  }
  bool set_mpp_intra_refresh_mode(int value) {
    // Rockchip MPP exposes only row (0) and column (1) refresh. Its enum value
    // 2 is the end sentinel, not a sparse-block mode.
    if (value < 0 || value > 1) return false;
    if (get_settings().mpp_intra_refresh_mode == value) return true;
    unsafe_get_settings().mpp_intra_refresh_mode = value;
    persist(get_settings().mpp_intra_refresh_enable);
    return true;
  }
  bool set_mpp_intra_refresh_num(int value) {
    if (value < 1 || value > 32) return false;
    if (get_settings().mpp_intra_refresh_num == value) return true;
    unsafe_get_settings().mpp_intra_refresh_num = value;
    persist(get_settings().mpp_intra_refresh_enable);
    return true;
  }
  bool set_mpp_record_bitrate(int value_mbits) {
    if (value_mbits < 5 || value_mbits > 200) return false;
    unsafe_get_settings().mpp_record_bitrate_kbits = value_mbits * 1000;
    persist(false);
    if (m_video_recording_changed_callback)
      m_video_recording_changed_callback();
    return true;
  }
  bool set_mpp_record_qp_min(int value) {
    if (!openhd::validate_h26x_qp(value) ||
        value > get_settings().mpp_record_qp_max) return false;
    unsafe_get_settings().mpp_record_qp_min = value;
    persist(false);
    if (m_video_recording_changed_callback)
      m_video_recording_changed_callback();
    return true;
  }
  bool set_mpp_record_qp_max(int value) {
    if (!openhd::validate_h26x_qp(value) ||
        value < get_settings().mpp_record_qp_min) return false;
    unsafe_get_settings().mpp_record_qp_max = value;
    persist(false);
    if (m_video_recording_changed_callback)
      m_video_recording_changed_callback();
    return true;
  }
  bool set_mpp_debug_noise(int value) {
    if (value < 0 || value > 100) return false;
    unsafe_get_settings().mpp_debug_noise_percent = value;
    persist(false);
    notify_video_debug_changed();
    return true;
  }
  bool set_mpp_debug_packet_loss(int value) {
    if (value < 0 || value > 95) return false;
    unsafe_get_settings().mpp_debug_packet_loss_percent = value;
    persist(false);
    notify_video_debug_changed();
    return true;
  }
  bool set_rpi_libcamera_sensor_mode(int width, int height, int framerate) {
    if (!openhd::validate_video_width_height_fps(width, height, framerate)) {
      return false;
    }
    unsafe_get_settings().rpi_libcamera_sensor_mode.width = width;
    unsafe_get_settings().rpi_libcamera_sensor_mode.height = height;
    unsafe_get_settings().rpi_libcamera_sensor_mode.framerate = framerate;
    persist();
    return true;
  }
  bool set_rpi_libcamera_impl(int value) {
    if (value != RPI_LIBCAMERA_IMPL_GSTREAMER &&
        value != RPI_LIBCAMERA_IMPL_NATIVE) {
      return false;
    }
    if (unsafe_get_settings().rpi_libcamera_impl == value) {
      return true;
    }
    unsafe_get_settings().rpi_libcamera_impl = value;
    persist();
    // The backend is the concrete CameraStream implementation, so restarting
    // only the current pipeline cannot switch it. Let the parameter ACK reach
    // QOpenHD, then have the service supervisor reconstruct OHDVideoAir.
    openhd::TerminateHelper::instance().terminate_after(
        "Libcamera backend changed", std::chrono::seconds(1));
    return true;
  }
  bool set_rockchip_impl(int value) {
    if (value != ROCKCHIP_IMPL_GSTREAMER &&
        value != ROCKCHIP_IMPL_NATIVE_MPP) {
      return false;
    }
    auto& settings = unsafe_get_settings();
    const bool emergency = value == ROCKCHIP_IMPL_GSTREAMER;
    if (settings.rockchip_impl == value &&
        settings.rockchip_emergency_gstreamer == emergency) {
      return true;
    }
    const bool changed = settings.rockchip_impl != value;
    settings.rockchip_impl = value;
    if (uses_continuous_refresh_policy(value))
      settings.mpp_intra_refresh_enable = true;
    settings.rockchip_emergency_gstreamer = emergency;
    persist();
    if (!changed) return true;
    // The backend is the concrete CameraStream implementation. Delay process
    // termination so MAVLink can acknowledge and systemd can reconstruct it.
    openhd::TerminateHelper::instance().terminate_after(
        "Rockchip backend changed", std::chrono::seconds(1));
    return true;
  }
  bool set_mpp_debug_keyframe_loss(int value) {
    if (value < 0 || value > 95) return false;
    unsafe_get_settings().mpp_debug_keyframe_loss_percent = value;
    persist(false);
    notify_video_debug_changed();
    return true;
  }
  bool force_mpp_keyframe(int value) {
    if (value != 1 || !m_video_force_keyframe_callback) return false;
    m_video_force_keyframe_callback();
    return true;
  }
  bool set_mpp_debug_bitrate_sweep(int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    unsafe_get_settings().mpp_debug_bitrate_sweep = value != 0;
    persist(false);
    notify_video_debug_changed();
    return true;
  }
  bool set_mpp_debug_bitrate_min(int value_mbits) {
    if (value_mbits < 1 || value_mbits > 200 ||
        value_mbits * 1000 > get_settings().mpp_debug_bitrate_max_kbits)
      return false;
    unsafe_get_settings().mpp_debug_bitrate_min_kbits =
        clamp_video_bitrate_kbits(value_mbits * 1000);
    persist(false);
    notify_video_debug_changed();
    return true;
  }
  bool set_mpp_debug_bitrate_max(int value_mbits) {
    if (value_mbits < 1 || value_mbits > 200 ||
        value_mbits * 1000 < get_settings().mpp_debug_bitrate_min_kbits)
      return false;
    unsafe_get_settings().mpp_debug_bitrate_max_kbits =
        clamp_video_bitrate_kbits(value_mbits * 1000);
    persist(false);
    notify_video_debug_changed();
    return true;
  }
  bool set_mpp_debug_bitrate_period(int seconds) {
    if (seconds < 2 || seconds > 120) return false;
    unsafe_get_settings().mpp_debug_bitrate_period_seconds = seconds;
    persist(false);
    notify_video_debug_changed();
    return true;
  }
  bool set_air_recording(int recording_enable);
  // EXTRA - sets the air recording param to disabled when we run out of space -
  // this should be called in regular intervals
  void check_remaining_space_air_recording(bool call_callback);

  bool set_camera_rotation(int value) {
    if (!openhd::validate_camera_rotation(value)) {
      return false;
    }
    const bool same_dimensions =
        (get_settings().camera_rotation_degree % 180) == (value % 180);
    unsafe_get_settings().camera_rotation_degree = value;
    persist_orientation(same_dimensions);
    return true;
  }
  bool set_keyframe_interval(int value) {
    if (uses_continuous_refresh_policy(get_settings().rockchip_impl) &&
        get_settings().mpp_intra_refresh_enable)
      return set_mpp_intra_refresh_num(value);
    if (!openhd::validate_rpi_keyframe_interval(value)) return false;
    unsafe_get_settings().h26x_keyframe_interval = value;
    persist();
    return true;
  }
  int keyframe_interval_setting() const {
    const auto& settings = get_settings();
    return uses_continuous_refresh_policy(settings.rockchip_impl) &&
                   settings.mpp_intra_refresh_enable
               ? settings.mpp_intra_refresh_num : settings.h26x_keyframe_interval;
  }
  bool uses_continuous_refresh_policy([[maybe_unused]] int backend) const {
#ifdef OPENHD_ROCKCHIP_MPP_PRESENT
    const auto& platform = OHDPlatform::instance();
#ifdef OPENHD_PICO_MPI_PRESENT
    if (m_camera.requires_rockchip_rv_pipeline()) return true;
#endif
    return m_camera.uses_zero3w_native_mpp(platform.platform_type) ||
           m_camera.uses_rk356x_native_csi(platform.platform_type) ||
           (backend == ROCKCHIP_IMPL_NATIVE_MPP &&
            (m_camera.requires_rockchip1126_mpp_csi_pipeline() ||
             m_camera.requires_rockchip1126_mpp_testsrc_pipeline()));
#else
    return false;
#endif
  }
  bool set_intra_refresh_type(int value) {
    if (!openhd::validate_rpi_intra_refresh_type(value)) return false;
    unsafe_get_settings().h26x_intra_refresh_type = value;
    persist();
    return true;
  }
  bool set_h26x_num_slices(int value) {
    unsafe_get_settings().h26x_num_slices = value;
    persist();
    return true;
  }
  bool set_nxp_enable_aud(int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    unsafe_get_settings().nxp_enable_aud = static_cast<bool>(value);
    persist();
    return true;
  }
  bool set_openhd_flip(int value) {
    if (!(value >= OPENHD_FLIP_NONE &&
          value <= OPENHD_FLIP_VERTICAL_AND_HORIZONTAL))
      return false;
    unsafe_get_settings().openhd_flip = value;
    persist_orientation();
    return true;
  }
  bool set_openhd_iso(int value) {
    if (value < 0) return false;
    unsafe_get_settings().openhd_iso = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f new_mgain -p1 " << value;
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_veye_wbmode(int value) {
    if (value < 0) return false;
    unsafe_get_settings().veye_wbmode = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f wbmode -p1 0x" << std::hex << value;
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_veye_cameramode(int value) {
    if (value < 0) return false;
    unsafe_get_settings().veye_cameramode = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f cameramode -p1 0x" << std::hex << value;
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_veye_denoise(int value) {
    if (value < 0) return false;
    unsafe_get_settings().veye_denoise = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f denoise -p1 0x" << std::hex << value;
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_veye_wdrbtargetbr(int value) {
    if (value < 0) return false;
    unsafe_get_settings().veye_wdrbtargetbr = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f wdrbtargetbr -p1 0x" << std::hex << value;
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_veye_mshutter(int value) {
    if (value < 0) return false;
    unsafe_get_settings().veye_mshutter = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f mshutter -p1 0x" << std::hex << value;
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_veye_framerate(int value) {
    if (value < 0) return false;
    unsafe_get_settings().veye_framerate = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f nodf -p1 " << value;
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_openhd_brightness(int value) {
    if (!openhd::validate_openhd_brightness(value)) return false;
    unsafe_get_settings().openhd_brightness = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f brightness -p1 0x" << std::hex << (value / 2);
        system(cmd.str().c_str());
    }
    persist();
    return true;
  }
  bool set_openhd_sharpness(int value) {
    if (!openhd::validate_openhd_sharpness(value)) return false;
    unsafe_get_settings().openhd_sharpness = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f sharppen -p1 0x" << std::hex << (value / 2) << " -p2 0x" << std::hex << (value / 2);
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_openhd_contrast(int value) {
    if (!openhd::validate_openhd_contrast(value)) return false;
    unsafe_get_settings().openhd_contrast = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f contrast -p1 0x" << std::hex << ((value * 255) / 200);
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_openhd_saturation(int value) {
    if (!openhd::validate_openhd_saturation(value)) return false;
    unsafe_get_settings().openhd_saturation = value;
    if (m_camera.supports_legacy_veye_controls()) {
        std::stringstream cmd;
        cmd << "veye_mipi_i2c.sh -w -f saturation -p1 0x" << std::hex << (value / 2);
        system(cmd.str().c_str());
    }
    persist(true);
    return true;
  }
  bool set_rpi_libcamera_ev_value(int value) {
    if (!openhd::validate_rpi_libcamera_ev_value(value)) return false;
    unsafe_get_settings().rpi_libcamera_ev_value = value;
    persist(true);
    return true;
  }
  bool set_rpi_libcamera_denoise_index(int value) {
    if (!openhd::validate_rpi_libcamera_doenise_index(value)) return false;
    unsafe_get_settings().rpi_libcamera_denoise_index = value;
    persist(true);
    return true;
  }
  bool set_rpi_libcamera_awb_index(int value) {
    if (!openhd::validate_rpi_libcamera_awb_index(value)) return false;
    unsafe_get_settings().rpi_libcamera_awb_index = value;
    persist(true);
    return true;
  }
  bool set_rpi_libcamera_metering_index(int value) {
    if (!openhd::validate_rpi_libcamera_metering_index(value)) return false;
    unsafe_get_settings().rpi_libcamera_metering_index = value;
    persist(true);
    return true;
  }
  bool set_rpi_libcamera_exposure_index(int value) {
    if (!openhd::validate_rpi_libcamera_exposure_index(value)) return false;
    unsafe_get_settings().rpi_libcamera_exposure_index = value;
    persist(true);
    return true;
  }
  bool set_rpi_libcamera_shutter_microseconds(int value) {
    if (!openhd::validate_rpi_libcamera_shutter_microseconds(value))
      return false;
    unsafe_get_settings().rpi_libcamera_shutter_microseconds = value;
    persist(true);
    return true;
  }
  bool set_encryption_enable(int enable) {
    if (!openhd::validate_yes_or_no(enable)) return false;
    unsafe_get_settings().enable_ultra_secure_encryption = enable;
    // Doesn't need restart of the camera pipeline, weather to encrypt or not is
    // passed per frame to wb
    persist(false);
    return true;
  }
  bool set_infiray_custom_control_zoom_absolute_colorpalete(int value) {
    if (!openhd::thermal::valid_palette(value))
      return false;
    unsafe_get_settings().infiray_custom_control_zoom_absolute_colorpalete =
        value;
    persist(false);  // No restart required
    openhd::thermal::apply_palette(m_camera.usb_v4l2_device_number, value);
    return true;
  }
  // The CSI to HDMI adapter has an annoying bug where it actually doesn't allow
  // changing the framerate but takes whatever the host provides (e.g. the hdmi
  // card). Util to check if we need to apply the "reduce bitrate by half" NOTE:
  // This is not completely correct - it assumes the provider (e.g. gopro)
  // always gives 60fps and in case the user selects 720p@49fps for example, the
  // bitrate is too low. However, rather be too low than too high - the user can
  // always go higher if he needs to.
  bool requires_half_bitrate_workaround() const {
    if (m_camera.camera_type == X_CAM_TYPE_RPI_MMAL_HDMI_TO_CSI &&
        get_settings().streamed_video_format.framerate != 60)
      return true;
    return false;
  }
  // Settings hacky end
 private:
  void persist_orientation(bool same_dimensions = true) {
    const auto& s = get_settings();
    // Half turns and mirrors retain the encoded dimensions. Native MPP can
    // change these on the next frame without restarting capture or the ISP.
    if (same_dimensions && m_video_orientation_callback &&
        (s.camera_rotation_degree == 0 || s.camera_rotation_degree == 180)) {
      persist(false);
      m_video_orientation_callback(s.camera_rotation_degree, s.openhd_flip);
    } else {
      persist();
    }
  }
  void notify_video_debug_changed() {
    if (m_video_debug_changed_callback) m_video_debug_changed_callback();
  }
  // Camera info is immutable
  const XCamera m_camera;
  VIDEO_BITRATE_CHANGED_CALLBACK m_video_bitrate_changed_callback = nullptr;
  VIDEO_QP_CHANGED_CALLBACK m_video_qp_changed_callback = nullptr;
  VIDEO_RECORDING_CHANGED_CALLBACK m_video_recording_changed_callback = nullptr;
  VIDEO_DEBUG_CHANGED_CALLBACK m_video_debug_changed_callback = nullptr;
  VIDEO_FORCE_KEYFRAME_CALLBACK m_video_force_keyframe_callback = nullptr;
  VIDEO_ORIENTATION_CALLBACK m_video_orientation_callback = nullptr;
  std::function<void()> m_video_scale_changed;
  std::function<void(int)> m_video_detection_callback;

 private:
  [[nodiscard]] std::string get_unique_filename() const override {
    std::stringstream ss;
    ss << m_camera.cam_type_as_verbose_string() << "_" << m_camera.index
       << ".json";
    return ss.str();
  }
  std::optional<CameraSettings> impl_deserialize(
      const std::string& file_as_string) const override;
  std::string imp_serialize(const CameraSettings& data) const override;
  [[nodiscard]] CameraSettings create_default() const override {
    auto ret = CameraSettings{};
    if (m_camera.camera_type == X_CAM_TYPE_EXTERNAL_IP) {
      ret.ip_camera_pipeline = DEFAULT_IP_CAMERA_PIPELINE;
      ret.ip_camera_address = DEFAULT_IP_CAMERA_ADDRESS;
    }
    if (OHDPlatform::instance().is_rpi5()) {
      ret.force_sw_encode = true;
    }
    auto default_resolution = m_camera.get_default_resolution_fps();
    if (m_camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY &&
        arducam_modes::custom_arducam_openhd_profile()) {
      // Only the explicitly selected, qualified ARDUCAM_OPENHD board profile gets
      // the tested fast-mode defaults. Saved settings remain authoritative.
      default_resolution = {1280, 720, 120};
      ret.h26x_bitrate_kbits = 11000;
    }
    ret.streamed_video_format.width = default_resolution.width_px;
    ret.streamed_video_format.height = default_resolution.height_px;
    ret.streamed_video_format.framerate = default_resolution.fps;

    const auto& sysutil_settings =
        []() -> const std::optional<openhd::SysutilSettings>& {
      static const std::optional<openhd::SysutilSettings> cached =
          openhd::request_sysutil_settings();
      return cached;
    }();
    if (sysutil_settings.has_value()) {
      if (m_camera.index == 1 &&
          m_camera.camera_type == X_CAM_TYPE_EXTERNAL_IP) {
        if (sysutil_settings->has_camera2_ip_camera_address &&
            !sysutil_settings->camera2_ip_camera_address.empty()) {
          ret.ip_camera_address =
              sysutil_settings->camera2_ip_camera_address;
        }
        if (sysutil_settings->has_camera2_ip_camera_pipeline &&
            !sysutil_settings->camera2_ip_camera_pipeline.empty()) {
          ret.ip_camera_pipeline =
              sysutil_settings->camera2_ip_camera_pipeline;
        }
      }
      std::string requested_resolution_fps;
      if (m_camera.index == 0 && sysutil_settings->has_camera_resolution_fps) {
        requested_resolution_fps = sysutil_settings->camera_resolution_fps;
      } else if (m_camera.index == 1 &&
                 sysutil_settings->has_camera2_resolution_fps) {
        requested_resolution_fps = sysutil_settings->camera2_resolution_fps;
      }

      if (!requested_resolution_fps.empty()) {
        const auto requested_format =
            parse_video_format(requested_resolution_fps);
        if (requested_format.has_value()) {
          const auto supported_formats = m_camera.get_supported_resolutions();
          const auto supported_it = std::find_if(
              supported_formats.begin(), supported_formats.end(),
              [&](const ResolutionFramerate& candidate) {
                return candidate.width_px == requested_format->width_px &&
                       candidate.height_px == requested_format->height_px &&
                       candidate.fps == requested_format->fps;
              });
          if (supported_it != supported_formats.end()) {
            ret.streamed_video_format.width = requested_format->width_px;
            ret.streamed_video_format.height = requested_format->height_px;
            ret.streamed_video_format.framerate = requested_format->fps;
            openhd::log::get_default()->debug(
                "Using sysutils camera{} resolution override {}",
                m_camera.index + 1, requested_resolution_fps);
          } else {
            openhd::log::get_default()->warn(
                "Ignoring unsupported sysutils camera{} resolution override {}",
                m_camera.index + 1, requested_resolution_fps);
          }
        } else {
          openhd::log::get_default()->warn(
              "Ignoring invalid sysutils camera{} resolution override {}",
              m_camera.index + 1, requested_resolution_fps);
        }
      }
    }

    if (OHDPlatform::instance().is_x20()) {
      // Better choice for the x20
      ret.h26x_keyframe_interval = 8;
    }
    if (uses_continuous_refresh_policy(ret.rockchip_impl)) {
      ret.mpp_intra_refresh_enable = true;
      ret.mpp_intra_refresh_num = 8;
    }
    if (m_camera.requires_rockchip3_mpp_pipeline() ||
        m_camera.requires_rockchip5_mpp_pipeline()) {
      ret.rk_bitrate_pid_enable = true;
    }
    return ret;
  }
};

#endif  // OPENHD_OPENHD_OHD_VIDEO_INC_CAMERA_HOLDER_H_
