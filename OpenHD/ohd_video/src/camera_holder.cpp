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
 * Â© OpenHD, All Rights Reserved.
 ******************************************************************************/

#include "camera_holder.h"

#ifdef OPENHD_GSTREAMER_PRESENT
#include <gst/gst.h>
#endif

#include "config_paths.h"
#include "include_json.hpp"
#include "openhd_spdlog_include.h"
#ifdef OPENHD_ROCKCHIP_MPP_PRESENT
#include "openhd_detection_wire.hpp"
#include "rockchip_isp_controls.hpp"
#include "zero3w_isp_controls.hpp"
#endif

NLOHMANN_JSON_SERIALIZE_ENUM(VideoCodec, {
                                             {VideoCodec::H264, "h264"},
                                             {VideoCodec::H265, "h265"},
                                         });

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(VideoFormat, videoCodec, width, height,
                                   framerate)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    CameraSettings, enable_streaming, ip_camera_pipeline, ip_camera_address,
    qp_max, qp_min, qp_pid_enable, rk_bitrate_pid_enable, mpp_center_roi_enable,
    mpp_intra_refresh_enable,
    mpp_intra_refresh_mode, mpp_intra_refresh_num, mpp_record_bitrate_kbits,
    mpp_record_qp_min, mpp_record_qp_max, mpp_debug_noise_percent,
    mpp_debug_packet_loss_percent, mpp_debug_keyframe_loss_percent,
    mpp_debug_bitrate_sweep,
    mpp_debug_bitrate_min_kbits, mpp_debug_bitrate_max_kbits,
    mpp_debug_bitrate_period_seconds, streamed_video_format, video_scale,
    rpi_libcamera_sensor_mode, rpi_libcamera_impl, rockchip_impl, rk_readout_mode, arducam_hdr, arducam_isp,
    h26x_bitrate_kbits, h26x_keyframe_interval, h26x_intra_refresh_type,
    h26x_num_slices, nxp_enable_aud, air_recording, camera_rotation_degree,
    npu_detection, npu_detection_model, npu_detection_detector, npu_detection_filter,
    openhd_flip,
    openhd_iso, veye_gx_isp, rockchip_isp, veye_framerate, veye_wbmode, veye_cameramode, veye_mshutter, veye_denoise, veye_wdrbtargetbr, openhd_brightness, openhd_sharpness, openhd_saturation, openhd_contrast,
    // rpi libcamera specific IQ params begin
    rpi_libcamera_ev_value, rpi_libcamera_denoise_index,
    rpi_libcamera_awb_index, rpi_libcamera_metering_index,
    rpi_libcamera_exposure_index, rpi_libcamera_shutter_microseconds,
    // rpi libcamera specific IQ params end
    force_sw_encode, enable_ultra_secure_encryption,
    infiray_custom_control_zoom_absolute_colorpalete)

std::optional<CameraSettings> CameraHolder::impl_deserialize(
    const std::string &file_as_string) const {
  const auto parsed_json =
      nlohmann::json::parse(file_as_string, nullptr, false);
  const bool missing_rk_bitrate_pid =
      parsed_json.is_discarded() ||
      !parsed_json.contains("rk_bitrate_pid_enable");
  const bool missing_ip_camera_pipeline =
      parsed_json.is_discarded() ||
      !parsed_json.contains("ip_camera_pipeline");
  const bool missing_ip_camera_address =
      parsed_json.is_discarded() ||
      !parsed_json.contains("ip_camera_address");
  const bool missing_rpi_libcamera_sensor_mode =
      parsed_json.is_discarded() ||
      !parsed_json.contains("rpi_libcamera_sensor_mode");
  auto parsed_settings = openhd_json_parse<CameraSettings>(file_as_string);
  if (parsed_settings.has_value() && missing_ip_camera_pipeline &&
      m_camera.camera_type == X_CAM_TYPE_EXTERNAL_IP) {
    parsed_settings->ip_camera_pipeline = DEFAULT_IP_CAMERA_PIPELINE;
  }
  if (parsed_settings.has_value() &&
      parsed_settings->ip_camera_pipeline ==
          LEGACY_T010_IP_CAMERA_PIPELINE) {
    parsed_settings->ip_camera_pipeline = DEFAULT_IP_CAMERA_PIPELINE;
    parsed_settings->ip_camera_address = DEFAULT_IP_CAMERA_ADDRESS;
  } else if (parsed_settings.has_value() &&
             parsed_settings->ip_camera_pipeline ==
                 LEGACY_MANAGED_T010_IP_CAMERA_PIPELINE) {
    parsed_settings->ip_camera_pipeline = DEFAULT_IP_CAMERA_PIPELINE;
    if (missing_ip_camera_address ||
        parsed_settings->ip_camera_address.empty()) {
      parsed_settings->ip_camera_address = DEFAULT_IP_CAMERA_ADDRESS;
    }
  }
  if (parsed_settings.has_value() &&
      m_camera.camera_type == X_CAM_TYPE_EXTERNAL_IP &&
      (missing_ip_camera_address ||
       parsed_settings->ip_camera_address.empty())) {
    parsed_settings->ip_camera_address = DEFAULT_IP_CAMERA_ADDRESS;
  }
  if (parsed_settings.has_value()) {
    if (m_camera.requires_rockchip1126_mpp_csi_pipeline() ||
        m_camera.requires_rockchip1126_mpp_testsrc_pipeline()) {
      auto& settings = *parsed_settings;
      const auto emergency = parsed_json.find("rockchip_emergency_gstreamer");
      settings.rockchip_emergency_gstreamer =
          emergency != parsed_json.end() && emergency->is_boolean() &&
          emergency->get<bool>();
      settings.rockchip_impl = openhd::video::migrate_rockchip_backend(
          settings.rockchip_impl, settings.rockchip_emergency_gstreamer);
    }
    if (m_camera.camera_type == X_CAM_TYPE_LUCKFOX_SC3336) {
      auto& format = parsed_settings->streamed_video_format;
      const auto supported = m_camera.get_supported_resolutions();
      if (std::none_of(supported.begin(), supported.end(), [&](const auto& mode) {
            return mode.width_px == format.width &&
                   mode.height_px == format.height && mode.fps == format.framerate;
          })) {
        const auto fallback = create_default().streamed_video_format;
        format.width = fallback.width;
        format.height = fallback.height;
        format.framerate = fallback.framerate;
      }
    }
    if (!valid_scale(parsed_settings->video_scale)) parsed_settings->video_scale = 0;
    if (missing_rpi_libcamera_sensor_mode) {
      parsed_settings->rpi_libcamera_sensor_mode =
          VideoFormat{VideoCodec::H264, 0, 0, 0};
    }
    parsed_settings->h26x_bitrate_kbits =
        std::clamp(parsed_settings->h26x_bitrate_kbits, 1000,
                   get_max_video_bitrate_kbits());
    if (uses_continuous_refresh_policy(parsed_settings->rockchip_impl))
      parsed_settings->mpp_intra_refresh_enable = true;
    // Older settings could contain mode 2, which is outside MPP's enum.
    if (parsed_settings->mpp_intra_refresh_mode != 1) {
      parsed_settings->mpp_intra_refresh_mode = 0;
    }
    parsed_settings->mpp_intra_refresh_num =
        std::clamp(parsed_settings->mpp_intra_refresh_num, 1, 32);
    parsed_settings->mpp_debug_noise_percent =
        std::clamp(parsed_settings->mpp_debug_noise_percent, 0, 100);
    parsed_settings->mpp_debug_packet_loss_percent =
        std::clamp(parsed_settings->mpp_debug_packet_loss_percent, 0, 95);
    parsed_settings->mpp_debug_keyframe_loss_percent =
        std::clamp(parsed_settings->mpp_debug_keyframe_loss_percent, 0, 95);
    parsed_settings->mpp_debug_bitrate_min_kbits = std::clamp(
        parsed_settings->mpp_debug_bitrate_min_kbits, 1000,
        get_max_video_bitrate_kbits());
    parsed_settings->mpp_debug_bitrate_max_kbits = std::clamp(
        parsed_settings->mpp_debug_bitrate_max_kbits,
        parsed_settings->mpp_debug_bitrate_min_kbits,
        get_max_video_bitrate_kbits());
    parsed_settings->mpp_debug_bitrate_period_seconds = std::clamp(
        parsed_settings->mpp_debug_bitrate_period_seconds, 2, 120);
  }
  if (parsed_settings.has_value() && OHDPlatform::instance().is_rpi5()) {
    parsed_settings->force_sw_encode = true;
  }
  if (parsed_settings.has_value() && missing_rk_bitrate_pid &&
      (m_camera.requires_rockchip3_mpp_pipeline() ||
       m_camera.requires_rockchip5_mpp_pipeline())) {
    parsed_settings->rk_bitrate_pid_enable = true;
  }
  return parsed_settings;
}

std::string CameraHolder::imp_serialize(const CameraSettings &data) const {
  nlohmann::json tmp = data;
  if (data.rockchip_emergency_gstreamer)
    tmp["rockchip_emergency_gstreamer"] = true;
  return tmp.dump(4);
}

bool CameraHolder::supports_video_scale() const {
  if (m_camera.requires_x20_cedar_pipeline()) {
#ifdef OPENHD_GSTREAMER_PRESENT
    // Older X20 images have sunxisrc without a configurable Cedar output.
    static const bool cedar_can_scale = [] {
      if (!gst_init_check(nullptr, nullptr, nullptr)) return false;
      auto* source = gst_element_factory_make("sunxisrc", nullptr);
      if (!source) return false;
      const bool supported = g_object_class_find_property(
          G_OBJECT_GET_CLASS(source), "output-height") != nullptr;
      gst_object_unref(source);
      return supported;
    }();
    return cedar_can_scale;
#else
    return false;
#endif
  }
  return m_camera.requires_rpi_mmal_pipeline() ||
         m_camera.requires_rpi_libcamera_pipeline() ||
         m_camera.requires_rpi_veye_pipeline() ||
         m_camera.requires_rockchip3_mpp_pipeline() ||
         m_camera.requires_rockchip5_mpp_pipeline() ||
         m_camera.requires_rockchip_rv_pipeline() ||
         m_camera.requires_rockchip1126_mpp_csi_pipeline() ||
         m_camera.requires_rockchip1126_mpp_testsrc_pipeline() ||
         m_camera.requires_a733_pipeline() || m_camera.requires_orqa_pipeline() ||
         m_camera.requires_nxp_imx8_v4l2_pipeline() ||
         is_usb_camera(m_camera.camera_type) ||
         m_camera.camera_type == X_CAM_TYPE_NVIDIA_XAVIER_IMX577 ||
         m_camera.camera_type == X_CAM_TYPE_QC_IMX577 ||
         m_camera.camera_type == X_CAM_TYPE_DUMMY_SW ||
         m_camera.camera_type == X_CAM_TYPE_DEVELOPMENT_FILESRC;
}

std::vector<openhd::Setting> CameraHolder::get_all_settings() {
  std::vector<openhd::Setting> ret;
  if (m_camera.camera_type == X_CAM_TYPE_EXTERNAL_IP) {
    auto c_ip_camera_address = [this](std::string, std::string value) {
      return set_ip_camera_address(value);
    };
    ret.push_back(openhd::Setting{
        "IP_CAM_ADDRESS",
        openhd::StringSetting{get_settings().ip_camera_address,
                              c_ip_camera_address}});
    auto c_ip_camera_pipeline = [this](std::string, std::string value) {
      return set_ip_camera_pipeline(value);
    };
    ret.push_back(openhd::Setting{
        "IP_CAM_PIPELINE",
        openhd::StringSetting{get_settings().ip_camera_pipeline,
                              c_ip_camera_pipeline}});
  }
  if (supports_video_scale()) {
    auto select_scale = [this](std::string, int value) {
      if (!supports_video_scale_height(value, get_settings().streamed_video_format))
        return false;
      if (get_settings().video_scale != value) {
        unsafe_get_settings().video_scale = value;
        persist(!m_video_scale_changed);
        if (m_video_scale_changed) m_video_scale_changed();
      }
      return true;
    };
    ret.push_back({"VIDEO_SCALE", openhd::IntSetting{get_settings().video_scale, select_scale,
        [this] { return get_settings().video_scale; }}});
  }
  if (!OHDPlatform::instance().is_x20()) {
    auto c_width_height_framerate = [this](std::string, std::string value) {
      auto tmp_opt = parse_video_format(value);
      if (tmp_opt.has_value()) {
        const auto &tmp = tmp_opt.value();
        return set_video_width_height_framerate(tmp.width_px, tmp.height_px,
                                                tmp.fps);
      }
      return false;
    };
    // Width, height and FPS are done together
    const auto format_string = openhd::video_format_from_int_values(
        get_settings().streamed_video_format.width,
        get_settings().streamed_video_format.height,
        get_settings().streamed_video_format.framerate);
    ret.push_back(openhd::Setting{
        "RESOLUTION_FPS",
        openhd::StringSetting{format_string, c_width_height_framerate, [this]() {
          const auto& f = get_settings().streamed_video_format;
          return openhd::video_format_from_int_values(f.width,f.height,f.framerate);
        }}});
  }
  if (m_camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY &&
      arducam_modes::live_supported()) {
    for (const auto& control : arducam_modes::controls) {
      if (control.index == 9 && !arducam_modes::control_supported(control)) continue;
      auto stored=get_settings().arducam_isp.find(control.id);
      const int value=stored==get_settings().arducam_isp.end()?
          arducam_modes::default_value(control,get_settings().arducam_hdr):stored->second;
      ret.push_back(openhd::Setting{control.id,openhd::IntSetting{value,
        [this,control](std::string,int value) {
          if (control.index == 8 && value == 0 && get_settings().arducam_hdr) return false;
          if(!arducam_modes::write_control(control,value))return false;
          unsafe_get_settings().arducam_isp[control.id]=value;
          persist(false);return true;
        },[this,control]() {
          auto it=get_settings().arducam_isp.find(control.id);
          return it==get_settings().arducam_isp.end()?
              arducam_modes::default_value(control,get_settings().arducam_hdr):it->second;
        }}});
    }
  }
  if (has_arducam_hdr()) {
    ret.push_back(openhd::Setting{"ARDUCAM_HDR", openhd::IntSetting{
        get_settings().arducam_hdr,
        [this](std::string, int value) { return set_arducam_hdr(value); },
        [this]() { return get_settings().arducam_hdr; }}});
    ret.push_back(openhd::Setting{"ARDUCAM_HDR_INFO", openhd::StringSetting{
        "3-exposure HDR; full-field binning; 30 fps; manual exposure; ISP tuning experimental",
        [](std::string,std::string) { return false; }},nullptr,true});
  }
  if (has_rk_camera_modes()) {
    ret.push_back(openhd::Setting{"RK_CAM_MODE", openhd::IntSetting{
      get_settings().rk_readout_mode,
      [this](std::string,int value) { return set_rk_readout_mode(value); },
      [this]() { return get_settings().rk_readout_mode; }}});
    const bool aura = rk_camera_modes::register_driver_present();
    ret.push_back(openhd::Setting{"RK_FPS_LOCK", openhd::IntSetting{
      aura ? 1 : 0, [](std::string,int) { return false; }},nullptr,true});
    for (int mode = 0; mode < 3; ++mode) {
      const char* id = mode == 0 ? "RK_FMT_FULL" : mode == 1 ? "RK_FMT_CROP" : "RK_FMT_HDR";
      ret.push_back(openhd::Setting{id, openhd::StringSetting{
        rk_camera_modes::format_list(aura,mode), [](std::string,std::string) { return false; }},nullptr,true});
    }
    ret.push_back(openhd::Setting{"RK_HDR_STATUS", openhd::StringSetting{
      aura ? "ClearHDR DCG merge; cropped HDR experimental" : "HDR unavailable: X21 ISP merge not integrated", [](std::string,std::string) { return false; }},nullptr,true});
  }
  if (m_camera.requires_rpi_libcamera_pipeline()) {
    auto c_sensor_mode = [this](std::string, std::string value) {
      const auto mode = parse_video_format(value);
      if (!mode.has_value()) return false;
      return set_rpi_libcamera_sensor_mode(
          mode->width_px, mode->height_px, mode->fps);
    };
    const auto mode_string = openhd::video_format_from_int_values(
        get_settings().rpi_libcamera_sensor_mode.width,
        get_settings().rpi_libcamera_sensor_mode.height,
        get_settings().rpi_libcamera_sensor_mode.framerate);
    ret.push_back(openhd::Setting{
        "SENSOR_MODE", openhd::StringSetting{mode_string, c_sensor_mode, [this]() {
          const auto& mode = get_settings().rpi_libcamera_sensor_mode;
          return openhd::video_format_from_int_values(
              mode.width, mode.height, mode.framerate);
        }}});

    auto c_libcamera_impl = [this](std::string, int value) {
      return set_rpi_libcamera_impl(value);
    };
    ret.push_back(openhd::Setting{
        "LIBCAMERA_IMPL",
        openhd::IntSetting{get_settings().rpi_libcamera_impl,
                           c_libcamera_impl}});
  }
#if defined(OPENHD_ROCKCHIP_MPP_PRESENT) && \
    defined(OPENHD_GSTREAMER_PRESENT)
  if (m_camera.requires_rockchip1126_mpp_csi_pipeline() ||
      m_camera.requires_rockchip1126_mpp_testsrc_pipeline()) {
    auto c_rockchip_impl = [this](std::string, int value) {
      return set_rockchip_impl(value);
    };
    ret.push_back(openhd::Setting{
        "ROCKCHIP_IMPL",
        openhd::IntSetting{get_settings().rockchip_impl, c_rockchip_impl}});
  }
#endif
  if (!OHDPlatform::instance().is_x20()) {
    auto c_codec = [this](std::string, int value) {
      return set_video_codec(value);
    };
    ret.push_back(openhd::Setting{
        "VIDEO_CODEC",
        openhd::IntSetting{
            video_codec_to_int(get_settings().streamed_video_format.videoCodec),
            c_codec}});
  }
  if (m_camera.requires_nxp_imx8_v4l2_pipeline()) {
    auto c_nxp_aud = [this](std::string, int value) {
      return set_nxp_enable_aud(value);
    };
    ret.push_back(openhd::Setting{
        "NXP_ENABLE_AUD",
        openhd::IntSetting{static_cast<int>(get_settings().nxp_enable_aud),
                           c_nxp_aud}});
  }
  {
    // Supported by all cameras, since it has actually nothing to do with the
    // camera, only the link - but for the user, it is more of a camera setting
    auto cb_encryption = [this](std::string, int value) {
      return set_encryption_enable(value);
    };
    ret.push_back(openhd::Setting{
        "HIGH_ENCRYPTION",
        openhd::IntSetting{get_settings().enable_ultra_secure_encryption,
                           cb_encryption}});
  }
#ifdef OPENHD_ROCKCHIP_MPP_PRESENT
  if (m_camera.index == 0 &&
      m_camera.uses_zero3w_native_mpp(OHDPlatform::instance().platform_type) &&
      openhd::detection::available()) {
    const auto save_detection = [this] {
      persist(false);
      const auto& settings = get_settings();
      if (m_video_detection_callback) {
        m_video_detection_callback(openhd::detection::active_configuration(
            settings.npu_detection, settings.npu_detection_model,
            settings.npu_detection_detector, settings.npu_detection_filter));
      }
    };
    ret.push_back(openhd::Setting{
        "NPU_DETECT", openhd::IntSetting{get_settings().npu_detection,
          [this, save_detection](std::string, int value) {
            if (!openhd::validate_yes_or_no(value)) return false;
            unsafe_get_settings().npu_detection = static_cast<bool>(value);
            save_detection();
            return true;
          }}});
    ret.push_back(openhd::Setting{
        "NPU_FILTER", openhd::IntSetting{std::clamp(get_settings().npu_detection_filter, 0, 3),
          [this, save_detection](std::string, int value) {
            if (value < 0 || value > 3) return false;
            unsafe_get_settings().npu_detection_filter = value;
            save_detection();
            return true;
          }}});
    if (openhd::detection::nanodet_available()) {
      ret.push_back(openhd::Setting{
          "NPU_DETECTOR", openhd::IntSetting{get_settings().npu_detection_detector == 1 ? 1 : 0,
            [this, save_detection](std::string, int value) {
              if (value != 0 && value != 1) return false;
              if (value == 1 && !openhd::detection::nanodet_available()) return false;
              unsafe_get_settings().npu_detection_detector = value;
              save_detection();
              return true;
            }}});
    }
    if (openhd::detection::large_model_available()) {
      ret.push_back(openhd::Setting{
          "NPU_MODEL", openhd::IntSetting{get_settings().npu_detection_model == 1 ? 1 : 0,
            [this, save_detection](std::string, int value) {
              if (value != 0 && value != 1) return false;
              if (value == 1 && !openhd::detection::large_model_available()) return false;
              unsafe_get_settings().npu_detection_model = value;
              save_detection();
              return true;
            }}});
    }
  }
#endif
  const bool supports_rotation =
      (m_camera.requires_rpi_libcamera_pipeline() &&
       !OHDPlatform::instance().is_rpi5()) ||
      m_camera.requires_rpi_mmal_pipeline() ||
      m_camera.requires_orqa_pipeline() ||
      m_camera.x20_supports_basic_iq_params() ||
      m_camera.requires_rockchip5_mpp_pipeline() ||
      m_camera.requires_rockchip3_mpp_pipeline() ||
      m_camera.requires_rockchip_rv_pipeline() ||
      m_camera.requires_rockchip1126_mpp_csi_pipeline() ||
      m_camera.requires_rockchip1126_mpp_testsrc_pipeline() ||
      m_camera.camera_type == X_CAM_TYPE_DEVELOPMENT_FILESRC;
  if (supports_rotation) {
    auto c_rotation = [this](std::string, int value) {
      return set_camera_rotation(value);
    };
    ret.push_back(openhd::Setting{
        "ROTATION_DEG",
        openhd::IntSetting{get_settings().camera_rotation_degree, c_rotation}});
  }
  if (supports_rotation && !OHDPlatform::instance().is_luckfox_pico() &&
      !m_camera.requires_rockchip_rv_pipeline()) {
    auto c_openhd_flip = [this](std::string, int value) {
      return set_openhd_flip(value);
    };
    ret.push_back(openhd::Setting{
        "ROTATION_FLIP",
        openhd::IntSetting{get_settings().openhd_flip, c_openhd_flip}});
  }
  if (true) {
    auto c_enable_streaming = [this](std::string, int value) {
      return set_enable_streaming(value);
    };
    auto c_recording = [this](std::string, int value) {
      return set_air_recording(value);
    };
    ret.push_back(openhd::Setting{
        "STREAMING_E", openhd::IntSetting{get_settings().enable_streaming,
                                          c_enable_streaming}});
    ret.push_back(openhd::Setting{
        "AIR_RECORDING_E",
        openhd::IntSetting{get_settings().air_recording, c_recording}});
  }
  // if(m_camera.sensor_name!="unknown"){
  //   ret.emplace_back(openhd::create_read_only_string("V_CAM_SENSOR",m_camera.sensor_name));
  // }
  if (!OHDPlatform::instance().is_x20() && !OHDPlatform::instance().is_rpi5()) {
    auto cb = [this](std::string, int value) {
      if (!openhd::validate_yes_or_no(value)) return false;
      unsafe_get_settings().force_sw_encode = value;
      persist();
      return true;
    };
    ret.push_back(openhd::Setting{
        "FORCE_SW_ENC",
        openhd::IntSetting{get_settings().force_sw_encode, cb}});
  }
  if (true) {
    // NOTE: OpenHD stores the bitrate in kbit/s, but for now we use MBit/s for
    // the setting (Since that is something a normal user can make more sense
    // of) and just multiply the value in the callback
    auto c_bitrate = [this](std::string, int value) {
      return set_video_bitrate(value);
    };
    ret.push_back(openhd::Setting{
        "BITRATE_MBITS",
        openhd::IntSetting{
            static_cast<int>(get_settings().h26x_bitrate_kbits / 1000),
            c_bitrate,
            [this]() {
              return get_settings().h26x_bitrate_kbits / 1000;
            }},
        [this]() {
          if (!m_camera.uses_zero3w_native_mpp(OHDPlatform::instance().platform_type)) {
            return nlohmann::json::object();
          }
          return nlohmann::json{{"minimum", 1},
                                {"maximum", get_max_video_bitrate_kbits() / 1000},
                                {"choices", nlohmann::json::array()}};
        }});
  }
  if (true) {
    auto c_keyframe_interval = [this](std::string, int value) {
      return set_keyframe_interval(value);
    };
    ret.push_back(openhd::Setting{
        "KEYFRAME_I", openhd::IntSetting{keyframe_interval_setting(),
                                         c_keyframe_interval,
                                         [this]() { return keyframe_interval_setting(); }},
        [this]() {
          if (uses_continuous_refresh_policy(get_settings().rockchip_impl) &&
              get_settings().mpp_intra_refresh_enable) {
            return nlohmann::json{{"minimum", 1}, {"maximum", 32},
                                  {"description", "Intra-refresh blocks per frame while rolling refresh is enabled."}};
          }
          return nlohmann::json::object();
        }});
  }
  if (true) {
    auto c_qp_min = [this](std::string, int value) {
      return set_qp_min(value);
    };
    auto c_qp_max = [this](std::string, int value) {
      return set_qp_max(value);
    };
    auto c_qp_pid_enable = [this](std::string, int value) {
      return set_qp_pid_enable(value);
    };
    ret.push_back(openhd::Setting{
        "QP_MIN", openhd::IntSetting{get_settings().qp_min, c_qp_min}});
    ret.push_back(openhd::Setting{
        "QP_MAX", openhd::IntSetting{get_settings().qp_max, c_qp_max}});
    ret.push_back(openhd::Setting{
        "QP_PID_ENABLE",
        openhd::IntSetting{static_cast<int>(get_settings().qp_pid_enable),
                           c_qp_pid_enable}});
  }
  if (m_camera.requires_rockchip3_mpp_pipeline() ||
      m_camera.requires_rockchip5_mpp_pipeline()) {
    auto c_rk_bitrate_pid_enable = [this](std::string, int value) {
      return set_rk_bitrate_pid_enable(value);
    };
    ret.push_back(openhd::Setting{
        "RK_BITRATE_PID",
        openhd::IntSetting{
            static_cast<int>(get_settings().rk_bitrate_pid_enable),
            c_rk_bitrate_pid_enable}});
  }
  const bool rv1126_mpp_camera = m_camera.requires_rockchip1126_mpp_csi_pipeline() ||
                                m_camera.requires_rockchip1126_mpp_testsrc_pipeline();
  auto add_mpp_param = [&ret](const char* name, int value, auto setter) {
    ret.push_back(openhd::Setting{name, openhd::IntSetting{value, setter}});
  };
  if (rv1126_mpp_camera) {
    add_mpp_param("MPP_REC_MBPS",
                  get_settings().mpp_record_bitrate_kbits / 1000,
                  [this](std::string, int value) {
                    return set_mpp_record_bitrate(value);
                  });
    add_mpp_param("MPP_REC_QPMIN", get_settings().mpp_record_qp_min,
                  [this](std::string, int value) {
                    return set_mpp_record_qp_min(value);
                  });
    add_mpp_param("MPP_REC_QPMAX", get_settings().mpp_record_qp_max,
                  [this](std::string, int value) {
                    return set_mpp_record_qp_max(value);
                  });
    add_mpp_param("DBG_NOISE", get_settings().mpp_debug_noise_percent,
                  [this](std::string, int value) {
                    return set_mpp_debug_noise(value);
                  });
    add_mpp_param("DBG_PKT_LOSS",
                  get_settings().mpp_debug_packet_loss_percent,
                  [this](std::string, int value) {
                    return set_mpp_debug_packet_loss(value);
                  });
    add_mpp_param("DBG_KEY_LOSS",
                  get_settings().mpp_debug_keyframe_loss_percent,
                  [this](std::string, int value) {
                    return set_mpp_debug_keyframe_loss(value);
                  });
    add_mpp_param("MPP_FORCE_IDR", 0, [this](std::string, int value) {
      return force_mpp_keyframe(value);
    });
    add_mpp_param("DBG_BR_SWEEP", get_settings().mpp_debug_bitrate_sweep,
                  [this](std::string, int value) {
                    return set_mpp_debug_bitrate_sweep(value);
                  });
    add_mpp_param("DBG_BR_MIN",
                  get_settings().mpp_debug_bitrate_min_kbits / 1000,
                  [this](std::string, int value) {
                    return set_mpp_debug_bitrate_min(value);
                  });
    add_mpp_param("DBG_BR_MAX",
                  get_settings().mpp_debug_bitrate_max_kbits / 1000,
                  [this](std::string, int value) {
                    return set_mpp_debug_bitrate_max(value);
                  });
    add_mpp_param("DBG_BR_PERIOD",
                  get_settings().mpp_debug_bitrate_period_seconds,
                  [this](std::string, int value) {
                    return set_mpp_debug_bitrate_period(value);
                  });
  }
  bool has_mpp_intra_refresh = rv1126_mpp_camera;
#ifdef OPENHD_PICO_MPI_PRESENT
  has_mpp_intra_refresh |= m_camera.requires_rockchip_rv_pipeline();
#endif
#ifdef OPENHD_ROCKCHIP_MPP_PRESENT
  const bool zero3w_mpp =
      m_camera.uses_zero3w_native_mpp(OHDPlatform::instance().platform_type) ||
      m_camera.uses_rk356x_native_csi(OHDPlatform::instance().platform_type);
  has_mpp_intra_refresh |= zero3w_mpp;
  if ((rv1126_mpp_camera &&
       get_settings().rockchip_impl == ROCKCHIP_IMPL_NATIVE_MPP) ||
      zero3w_mpp) {
    add_mpp_param("MPP_ROI_ENABLE", get_settings().mpp_center_roi_enable,
                  [this](std::string, int value) {
                    return set_mpp_center_roi_enable(value);
                  });
  }
#endif
  if (has_mpp_intra_refresh) {
    add_mpp_param("MPP_IR_ENABLE", get_settings().mpp_intra_refresh_enable,
                  [this](std::string, int value) {
                    return set_mpp_intra_refresh_enable(value);
                  });
    add_mpp_param("MPP_IR_MODE", get_settings().mpp_intra_refresh_mode,
                  [this](std::string, int value) {
                    return set_mpp_intra_refresh_mode(value);
                  });
    ret.push_back(openhd::Setting{
        "MPP_IR_NUM", openhd::IntSetting{
                          get_settings().mpp_intra_refresh_num,
                          [this](std::string, int value) {
                            return set_mpp_intra_refresh_num(value);
                          },
                          [this]() { return get_settings().mpp_intra_refresh_num; }}});
  }
  if (!uses_continuous_refresh_policy(get_settings().rockchip_impl)) {
    auto c_intra_refresh_type = [this](std::string, int value) {
      return set_intra_refresh_type(value);
    };
    ret.push_back(openhd::Setting{
        "INTRA_REFRESH",
        openhd::IntSetting{get_settings().h26x_intra_refresh_type,
                           c_intra_refresh_type}});
    auto c_h26x_num_slices = [this](std::string, int value) {
      return set_h26x_num_slices(value);
    };
    ret.push_back(openhd::Setting{
        "N_SLICES",
        openhd::IntSetting{get_settings().h26x_num_slices, c_h26x_num_slices}});
  }
  if (m_camera.camera_type == X_CAM_TYPE_RPI_V4L2_VEYE_GX_IMX662) {
    for (const auto& control : veye_gx::controls) {
      const auto current = gx_isp_values.find(control.id);
      if (current == gx_isp_values.end()) {
        spdlog::warn("Cannot read GX ISP control {}", control.id);
        continue;
      }
      ret.push_back(openhd::Setting{control.id, openhd::IntSetting{
          current->second, [this, control](std::string, int value) {
            if (!veye_gx::set(control, value)) return false;
            gx_isp_values[control.id] = value;
            unsafe_get_settings().veye_gx_isp[control.id] = value;
            persist(false);
            return true;
          }}});
    }
  }
#ifdef OPENHD_ROCKCHIP_MPP_PRESENT
  const bool zero3w_imx462 = m_camera.index == 0 &&
      m_camera.camera_type == X_CAM_TYPE_ROCK_3_IMX462 &&
      OHDPlatform::instance().is_zero3w();
  const bool imx477 = m_camera.index == 0 &&
      m_camera.uses_rk356x_imx477(OHDPlatform::instance().platform_type);
  const auto* iq_profile = imx477 ? zero3w_isp::imx477_profile : zero3w_isp::imx462_profile;
  if ((zero3w_imx462 || imx477) && zero3w_isp::available(iq_profile)) {
    for (const auto& control : zero3w_isp::controls) {
      const auto& current = get_settings().rockchip_isp;
      const auto saved = current.find(control.id);
      openhd::Setting setting{control.id, openhd::IntSetting{
          saved == current.end() ? control.default_value : saved->second,
          [this, control, iq_profile](std::string, int requested) {
            if (requested < control.minimum || requested > control.maximum) return false;
            const auto& previous = get_settings().rockchip_isp;
            auto pending = previous;
            pending[control.id] = requested;
            if (!zero3w_isp::apply(iq_profile, pending, control.id)) {
              auto restore = previous;
              if (!restore.count(control.id)) restore[control.id] = control.default_value;
              (void)zero3w_isp::apply(iq_profile, restore, control.id);
              return false;
            }
            unsafe_get_settings().rockchip_isp = std::move(pending);
            persist(false);
            return true;
          }}};
      const std::string id = control.id;
      setting.metadata = [id] {
        using nlohmann::json;
        auto choices = json::array();
        if (id == "ISP_AE_MODE") {
          return json{{"description", "Auto adjusts shutter and gain within the "
              "selected frame rate. Manual uses the saved shutter and gain."}};
        }
        if (id == "ISP_AE_PROFILE") {
          return json{{"description", "Normal uses the tuned auto-exposure profile. "
              "Sport caps the shutter at 2 ms. Fly caps it at 4 ms and weights the "
              "lower part of the sensor image."}};
        }
        int first = 0, last = 0, step = 1;
        std::string unit;
        json metadata = json::object();
        if (id == "ISP_EXPOSURE_US") {
          first = 100; last = 4000; step = 100; unit = " us";
          metadata["description"] = "Manual shutter time, up to 4 ms. Applies live.";
        } else if (id == "ISP_GAIN") {
          first = 100; last = 800; step = 25; unit = "%";
        } else if (id == "ISP_WB_K") {
          first = 2000; last = 10000; step = 500; unit = " K";
        } else if (id == "ISP_GAMMA") {
          first = 50; last = 200; step = 10; unit = "%";
          choices.push_back({{"value", 0}, {"label", "Camera default"}});
          metadata["description"] = "Adjusts the camera's tone curve. Lower values "
              "darken midtones. Camera default restores the tuned curve.";
        } else {
          return json::object();
        }
        for (int value = first; value <= last; value += step) {
          choices.push_back({{"value", value}, {"label", std::to_string(value) + unit}});
        }
        metadata["choices"] = std::move(choices);
        return metadata;
      };
      ret.push_back(std::move(setting));
    }
  } else if (m_camera.index == 0 &&
      m_camera.camera_type != X_CAM_TYPE_X21_ARDUCAM_PIVARIETY &&
      (m_camera.uses_zero3w_native_mpp(OHDPlatform::instance().platform_type) ||
       (m_camera.requires_rockchip1126_mpp_csi_pipeline() &&
        get_settings().rockchip_impl == ROCKCHIP_IMPL_NATIVE_MPP))) {
    for (const auto& control : rockchip_isp::controls) {
      const auto height = get_settings().streamed_video_format.height;
      const auto current = rockchip_isp::access_control(control, height);
      if (!current) continue;
      const auto saved = get_settings().rockchip_isp.find(control.param);
      const int value = saved == get_settings().rockchip_isp.end()
          ? *current : saved->second;
      ret.push_back(openhd::Setting{control.param, openhd::IntSetting{
          value, [this, control](std::string, int requested) {
            if (!rockchip_isp::access_control(
                    control, get_settings().streamed_video_format.height,
                    requested)) return false;
            unsafe_get_settings().rockchip_isp[control.param] = requested;
            persist(false);
            return true;
          }}});
    }
  }
#endif
  // right now only supported by libcamera and (partially) x20
  const bool SUPPORTS_OPENHD_IQ = (m_camera.requires_rpi_libcamera_pipeline() &&
                                   !OHDPlatform::instance().is_rpi5()) ||
                                  m_camera.x20_supports_basic_iq_params();
  if (SUPPORTS_OPENHD_IQ) {
    auto cb_sharpness = [this](std::string, int value) {
      return set_openhd_sharpness(value);
    };
    ret.push_back(openhd::Setting{
        "SHARPNESS",
        openhd::IntSetting{get_settings().openhd_sharpness, cb_sharpness}});
    auto cb_contrast = [this](std::string, int value) {
      return set_openhd_contrast(value);
    };
    ret.push_back(openhd::Setting{
        "CONTRAST",
        openhd::IntSetting{get_settings().openhd_contrast, cb_contrast}});
    auto cb_saturation = [this](std::string, int value) {
      return set_openhd_saturation(value);
    };
    ret.push_back(openhd::Setting{
        "SATURATION",
        openhd::IntSetting{get_settings().openhd_saturation, cb_saturation}});
    auto c_brightness = [this](std::string, int value) {
      return set_openhd_brightness(value);
    };
    ret.push_back(openhd::Setting{
        "BRIGHTNESS",
        openhd::IntSetting{get_settings().openhd_brightness, c_brightness}});
    if (m_camera.requires_rpi_mmal_pipeline() || m_camera.requires_rpi_libcamera_pipeline() || m_camera.supports_legacy_veye_controls()) {
      auto cb_iso = [this](std::string, int value) {
        return set_openhd_iso(value);
      };
      ret.push_back(openhd::Setting{
          "ISO",
          openhd::IntSetting{get_settings().openhd_iso, cb_iso}});
    }
    if (m_camera.supports_legacy_veye_controls()) {
      auto cb_framerate = [this](std::string, int value) {
        return set_veye_framerate(value);
      };
      ret.push_back(openhd::Setting{
          "VEYE_FRAMERATE",
          openhd::IntSetting{get_settings().veye_framerate, cb_framerate}});
      auto cb_wbmode = [this](std::string, int value) { return set_veye_wbmode(value); };
      ret.push_back(openhd::Setting{"VEYE_WBMODE", openhd::IntSetting{get_settings().veye_wbmode, cb_wbmode}});
      auto cb_cameramode = [this](std::string, int value) { return set_veye_cameramode(value); };
      ret.push_back(openhd::Setting{"VEYE_CAMERAMODE", openhd::IntSetting{get_settings().veye_cameramode, cb_cameramode}});
      auto cb_mshutter = [this](std::string, int value) { return set_veye_mshutter(value); };
      ret.push_back(openhd::Setting{"VEYE_MSHUTTER", openhd::IntSetting{get_settings().veye_mshutter, cb_mshutter}});
      auto cb_denoise = [this](std::string, int value) { return set_veye_denoise(value); };
      ret.push_back(openhd::Setting{"VEYE_DENOISE", openhd::IntSetting{get_settings().veye_denoise, cb_denoise}});
      auto cb_wdrbtargetbr = [this](std::string, int value) { return set_veye_wdrbtargetbr(value); };
      ret.push_back(openhd::Setting{"VEYE_WDRBTARGETBR", openhd::IntSetting{get_settings().veye_wdrbtargetbr, cb_wdrbtargetbr}});
    }
  }
  const bool SUPPORTS_IQ = m_camera.requires_rpi_libcamera_pipeline() &&
                           !OHDPlatform::instance().is_rpi5();
  // These are rpi libcamera specific image quality settings
  if (SUPPORTS_IQ) {
    auto cb_ev = [this](std::string, int value) {
      return set_rpi_libcamera_ev_value(value);
    };
    ret.push_back(openhd::Setting{
        "EXPOSURE_LC",
        openhd::IntSetting{get_settings().rpi_libcamera_ev_value, cb_ev}});

    auto cb_denoise = [this](std::string, int value) {
      return set_rpi_libcamera_denoise_index(value);
    };
    ret.push_back(openhd::Setting{
        "DENOISE_INDEX_LC",
        openhd::IntSetting{get_settings().rpi_libcamera_denoise_index,
                           cb_denoise}});
    auto cb_awb = [this](std::string, int value) {
      return set_rpi_libcamera_awb_index(value);
    };
    ret.push_back(openhd::Setting{
        "AWB_MODE_LC",
        openhd::IntSetting{get_settings().rpi_libcamera_awb_index, cb_awb}});
    auto cb_metring = [this](std::string, int value) {
      return set_rpi_libcamera_metering_index(value);
    };
    ret.push_back(openhd::Setting{
        "METERING_MODE_LC",
        openhd::IntSetting{get_settings().rpi_libcamera_metering_index,
                           cb_metring}});
    auto cb_exposure = [this](std::string, int value) {
      return set_rpi_libcamera_exposure_index(value);
    };
    ret.push_back(openhd::Setting{
        "EXPOSURE_MODE_LC",
        openhd::IntSetting{get_settings().rpi_libcamera_exposure_index,
                           cb_exposure}});
    auto cb_shutter = [this](std::string, int value) {
      return set_rpi_libcamera_shutter_microseconds(value);
    };
    ret.push_back(openhd::Setting{
        "SHUTTER_US_LC",
        openhd::IntSetting{get_settings().rpi_libcamera_shutter_microseconds,
                           cb_shutter}});
  }
  if (m_camera.is_camera_type_usb_infiray()) {
    auto cb_infiray = [this](std::string, int value) {
      return set_infiray_custom_control_zoom_absolute_colorpalete(value);
    };
    ret.push_back(openhd::Setting{
        "COLOR_PALETE",
        openhd::IntSetting{
            get_settings().infiray_custom_control_zoom_absolute_colorpalete,
            cb_infiray}});
  }
  for (auto& setting:ret) {
    setting.seed_allowed=created_defaults();
    if (setting.id == "VIDEO_SCALE") setting.metadata = [this] {
      const auto& settings = get_settings();
      auto choices = nlohmann::json::array({{{"value", 0}, {"label", "Off"}}});
      for (int height : scale_heights) {
        if (height == 0 ||
            (!supports_video_scale_height(height, settings.streamed_video_format) &&
             height != settings.video_scale)) continue;
        choices.push_back({{"value", height}, {"label", std::to_string(height) + "p"}});
      }
      return nlohmann::json{{"choices", choices}};
    };
    if (setting.id=="RESOLUTION_FPS") setting.metadata=[this] {
      auto choices=nlohmann::json::array();
      if (m_camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY && get_settings().arducam_hdr) {
        for (const char* f : {"1280x720@30", "1920x1080@30"})
          choices.push_back({{"value",f},{"label",f}});
      } else if (has_rk_camera_modes()) {
        for (const auto& f:rk_camera_modes::formats(rk_camera_modes::register_driver_present(),get_settings().rk_readout_mode)) {
          const auto value=openhd::video_format_from_int_values(f.width,f.height,f.fps);
          choices.push_back({{"value",value},{"label",value}});
        }
      } else {
        for (const auto& f:m_camera.get_supported_resolutions()) {
          const auto value=openhd::video_format_from_int_values(f.width_px,f.height_px,f.fps);
          choices.push_back({{"value",value},{"label",value}});
        }
      }
      return nlohmann::json{{"choices",choices},{"choicesSource",(has_rk_camera_modes() || get_settings().arducam_hdr != 0) ? "backend" : "camera-registry"},
                            {"enforce",has_rk_camera_modes() || get_settings().arducam_hdr != 0}};
    };
    if (m_camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY) {
      for(const auto& control:arducam_modes::controls) if(setting.id==control.id) {
        setting.metadata=[this,control] {
          auto choices=nlohmann::json::array();
          if (control.index == 8) {
            if (!get_settings().arducam_hdr)
              choices.push_back({{"value",0},{"label","Auto"}});
            choices.push_back({{"value",1},{"label","Manual"}});
            return nlohmann::json{{"choices",choices},{"enforce",true}};
          }
          if (control.index == 9) {
            return nlohmann::json{{"choices",nlohmann::json::array({
                {{"value",0},{"label","Normal"}},
                {{"value",1},{"label","Sport (2 ms shutter)"}},
                {{"value",2},{"label","Fly (ground priority, experimental)"}}})},
                {"enforce",true}};
          }
          for(int v=control.min;v<=control.max;v+=control.step)
            choices.push_back({{"value",v},{"label",control.index == 7 && v == 0 ?
                "sRGB (default)" : std::to_string(v)}});
          return nlohmann::json{{"choices",choices},{"enforce",true}};
        };
      }
    }
    if (setting.id=="ARDUCAM_HDR") setting.metadata=[] {
      return nlohmann::json{{"choices",nlohmann::json::array({
          {{"value",0},{"label","Standard"}},
          {{"value",1},{"label","3-exposure HDR (experimental)"}}})}, {"enforce",true}};
    };
    if (setting.id=="RK_CAM_MODE") setting.metadata=[this] {
      auto choices=nlohmann::json::array({{{"value",0},{"label","1080p"}},{{"value",1},{"label","720p"}}});
      if (rk_camera_modes::register_driver_present()) choices.push_back({{"value",2},{"label","HDR"}});
      return nlohmann::json{{"choices",choices},{"available",has_rk_camera_modes()},{"enforce",true}};
    };
  }
  return ret;
}

bool CameraHolder::set_air_recording(int recording_enable) {
  if (recording_enable != AIR_RECORDING_OFF &&
      recording_enable != AIR_RECORDING_ON &&
      recording_enable != AIR_RECORDING_AUTO_ARM_DISARM) {
    return false;
  }
  // Parameter clients may repeat the request until telemetry reports the new
  // recording state. Restarting the camera for an unchanged value can turn
  // that retry into a permanent restart loop.
  if (get_settings().air_recording == recording_enable) return true;

  if (recording_enable != AIR_RECORDING_OFF &&
      OHDPlatform::instance().is_zero3w() && !hasMountedVideoPartition()) {
    openhd::log::get_default()->warn("No writable recordings partition at /Video");
    return false;
  }
  if (recording_enable != AIR_RECORDING_OFF &&
      OHDFilesystemUtil::get_remaining_space_in_mb() <
          MINIMUM_AMOUNT_FREE_SPACE_FOR_AIR_RECORDING_MB) {
    // Corrected log statement
    openhd::log::get_default()->warn(
        "Not enough free space available. Remaining space: {} MB",
        OHDFilesystemUtil::get_remaining_space_in_mb());
    return false;
  }

  if (get_settings().air_recording == AIR_RECORDING_AUTO_ARM_DISARM &&
      (recording_enable == AIR_RECORDING_ON ||
       recording_enable == AIR_RECORDING_OFF)) {
    openhd::log::get_default()->warn("Auto record on arm disabled");
  }
  unsafe_get_settings().air_recording = recording_enable;
  persist();
  return true;
}

void CameraHolder::check_remaining_space_air_recording(bool call_callback) {
  static bool error_logged = false;

  // A missing removable volume can return without changing the recording mode.
  if (OHDPlatform::instance().is_zero3w() && !hasMountedVideoPartition()) return;

  if (OHDFilesystemUtil::get_remaining_space_in_mb() >
      MINIMUM_AMOUNT_FREE_SPACE_FOR_AIR_RECORDING_MB) {
    error_logged = false;
    return;
  }

  if (!error_logged) {
    openhd::log::get_default()->warn(
        "Not enough free space available. Remaining space: {} MB  ",
        OHDFilesystemUtil::get_remaining_space_in_mb());
    error_logged = true;
  }

  if (get_settings().air_recording != AIR_RECORDING_OFF) {
    openhd::log::get_default()->debug("Disabling air recording");
    unsafe_get_settings().air_recording = AIR_RECORDING_OFF;
    persist(call_callback);
  }
}
