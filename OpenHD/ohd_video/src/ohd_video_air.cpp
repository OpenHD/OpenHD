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

#include "ohd_video_air.h"
#include "openhd_link_usage.hpp"

#include <algorithm>
#include <utility>

#include "camera_discovery.h"
#include "gst_camera_process.h"
#include "camera_enums.hpp"
#include "libcamera_app_stream.h"
#ifdef OPENHD_NXP_V4L2_PRESENT
#include "nxp_v4l2_stream.h"
#endif
#ifdef OPENHD_GSTREAMER_AUDIO_PRESENT
#include "gstaudiostream.h"
#include "gstreamerstream.h"
#endif
#ifdef OPENHD_ROCKCHIP_MPP_PRESENT
#include "rockchip_mpp_stream.h"
#endif
#include "ip_camera_network.h"
#include "nalu/fragment_helper.h"
#include "openhd_config.h"
#include "openhd_reboot_util.h"
#include "openhd_sock.h"
#include "x21_camera_detection.h"

OHDVideoAir::OHDVideoAir(std::vector<XCamera> cameras,
                         std::shared_ptr<OHDLink> link, bool record_only)
    : m_link_handle(std::move(link)), m_record_only(record_only) {
  m_console = openhd::log::create_or_get("v_air");
  assert(m_console);
  assert(!cameras.empty());
  m_console->debug("OHDVideo::OHDVideo()");
  if (const auto settings = openhd::request_sysutil_settings();
      settings && settings->lte_configured && settings->lte_active) {
    m_native_fleet_address = settings->lte_fleetcontrol_address;
  }
  m_primary_video_forwarder = std::make_unique<openhd::UDPMultiForwarder>();
  m_secondary_video_forwarder = std::make_unique<openhd::UDPMultiForwarder>();
  m_audio_forwarder = std::make_unique<openhd::UDPMultiForwarder>();
  if (cameras.size() > MAX_N_CAMERAS) {
    m_console->warn("More than {} cameras, dropping cameras", MAX_N_CAMERAS);
    cameras.resize(MAX_N_CAMERAS);
  }
  m_generic_settings = std::make_unique<AirCameraGenericSettingsHolder>();
  auto& bitrate_actions = openhd::LinkActionHandler::instance();
  const bool automatic = m_generic_settings->get_settings().auto_link_bitrate < 0
      ? (!bitrate_actions.wb_legacy_auto_bitrate || bitrate_actions.wb_legacy_auto_bitrate())
      : m_generic_settings->get_settings().auto_link_bitrate != 0;
  bitrate_actions.register_auto_bitrate_setting([this](bool enabled) {
    if (m_generic_settings->get_settings().auto_link_bitrate != int(enabled)) {
      m_generic_settings->unsafe_get_settings().auto_link_bitrate = int(enabled);
      m_generic_settings->persist();
    }
    auto& actions = openhd::LinkActionHandler::instance();
    if (actions.wb_sync_auto_bitrate) actions.wb_sync_auto_bitrate(enabled);
  });
  bitrate_actions.set_video_auto_bitrate(automatic);
  if (m_generic_settings->get_settings().switch_primary_and_secondary &&
      cameras.size() == 2) {
    // swap cam 1 and cam 2 (primary and secondary) - aka if they are detected
    // in the wrong order
    auto cam1 = cameras.at(1);
    auto cam2 = cameras.at(0);
    cam1.index = 0;
    cam2.index = 1;
    cameras.resize(0);
    cameras.push_back(cam1);
    cameras.push_back(cam2);
  }
  std::vector<std::shared_ptr<CameraHolder>> camera_holders;
  for (const auto& camera : cameras) {
    camera_holders.emplace_back(std::make_unique<CameraHolder>(camera));
  }
  for (const auto& holder : camera_holders) {
    if (holder->get_camera().camera_type == X_CAM_TYPE_EXTERNAL_IP &&
        !holder->get_settings().ip_camera_address.empty()) {
      ensure_ip_camera_route(holder->get_settings().ip_camera_address);
      // Also writes migrated defaults so direct JSON editors expose the
      // per-camera address immediately.
      holder->persist(false);
    }
    // Apply persisted settings to plugin-managed cameras at startup.
    holder->notify_plugin_video_settings_changed();
  }
  if (m_record_only) {
    for (auto& camera_holder : camera_holders) {
      if (!camera_holder->set_air_recording(AIR_RECORDING_ON)) {
        m_console->warn("Record-only: unable to enable recording for camera {}",
                        camera_holder->get_camera().index);
      }
    }
  }
  assert(camera_holders.size() <= MAX_N_CAMERAS);
  for (auto& camera : camera_holders) {
    configure(camera);
  }
  restart_audio_stream();
  openhd::LinkActionHandler::instance().action_request_bitrate_change_register(
      [this](openhd::LinkActionHandler::LinkBitrateInformation lb) {
        this->handle_change_bitrate_request(lb);
      });
  auto cb_armed = [this](bool armed) { this->update_arming_state(armed); };
  openhd::ArmingStateHelper::instance().register_listener("ohd_video_air",
                                                          cb_armed);
  // On air, we start forwarding video (UDP) to all connected external device(s)
  if (!m_record_only) {
    openhd::ExternalDeviceManager::instance().register_listener(
        [this](openhd::ExternalDevice external_device, bool connected) {
          start_stop_forwarding_external_device(external_device, connected);
        });
  }
  // In case any non-demuxed recordings exists (e.g. due to a openhd crash,
  // unsafe shutdown,...)
  // GstRecordingDemuxer::instance().demux_all_remaining_mkv_files_async();
  m_console->debug("OHDVideo::running");
}

OHDVideoAir::~OHDVideoAir() {
  openhd::LinkActionHandler::instance().register_auto_bitrate_setting(nullptr);
  openhd::ArmingStateHelper::instance().unregister_listener("ohd_video_air");
  openhd::LinkActionHandler::instance().action_request_bitrate_change_register(
      nullptr);
  // Stop all the camera stream(s)
  m_camera_streams.resize(0);
  // stop audio if running
  {
    std::lock_guard<std::mutex> lock(m_audio_stream_mutex);
    m_audio_stream = nullptr;
  }
}

void OHDVideoAir::restart_audio_stream() {
  std::lock_guard<std::mutex> lock(m_audio_stream_mutex);
  m_audio_stream = nullptr;
  if (m_record_only ||
      m_generic_settings->get_settings().enable_audio ==
          OPENHD_AUDIO_DISABLE) {
    return;
  }
#ifdef OPENHD_GSTREAMER_AUDIO_PRESENT
  m_audio_stream = std::make_shared<GstAudioStream>(
      m_generic_settings->get_settings().audio_device,
      m_generic_settings->get_settings().audio_mic_gain_percent);
  m_audio_stream->set_link_cb(
      [this](const openhd::AudioPacket& packet) { on_audio_data(packet); });
  m_audio_stream->openhd_enable_audio_test =
      m_generic_settings->get_settings().enable_audio == OPENHD_AUDIO_TEST;
  m_audio_stream->openhd_enable_audio_example =
      m_generic_settings->get_settings().enable_audio == OPENHD_AUDIO_EXAMPLE;
  m_audio_stream->start_looping();
#else
  m_console->warn("Audio is unavailable when GStreamer is disabled");
#endif
}

void OHDVideoAir::configure(
    const std::shared_ptr<CameraHolder>& camera_holder) {
  const auto camera = camera_holder->get_camera();
  const bool rv1126_camera = camera.requires_rockchip1126_mpp_csi_pipeline() ||
                            camera.requires_rockchip1126_mpp_testsrc_pipeline();
  auto rockchip_backend = openhd::video::RockchipBackend::Unavailable;
  if (rv1126_camera) {
#if defined(OPENHD_ROCKCHIP_MPP_PRESENT) && !defined(OPENHD_PICO_MPI_PRESENT)
    constexpr bool native_mpp = true;
#else
    constexpr bool native_mpp = false;
#endif
#ifdef OPENHD_GSTREAMER_PRESENT
    constexpr bool gstreamer = true;
#else
    constexpr bool gstreamer = false;
#endif
    rockchip_backend = openhd::video::resolve_rockchip_backend(
        camera_holder->get_settings().rockchip_impl, native_mpp, gstreamer);
    if (rockchip_backend == openhd::video::RockchipBackend::Unavailable) {
      m_console->error("RV1126 camera backend unavailable: native MPP is standard; "
                       "install a build with native MPP or explicitly select the GStreamer emergency backend");
      return;
    }
    if (rockchip_backend == openhd::video::RockchipBackend::EmergencyGStreamer)
      m_console->warn("RV1126 GStreamer emergency backend selected: recording shares "
                      "the transmitted stream; independent high-quality recording requires native MPP");
  }
  auto frame_cb =
      [this, camera_holder, last_crypto_generation = uint64_t{0}](
          int stream_index,
          const openhd::FragmentedVideoFrame& fragmented_video_frame) mutable {
        if (m_link_handle && m_link_handle->take_keyframe_request(stream_index))
          camera_holder->force_mpp_keyframe(1);
        if (m_link_handle &&
            fragmented_video_frame.enable_ultra_secure_encryption) {
          const auto generation = m_link_handle->video_crypto_generation();
          if (generation && generation != last_crypto_generation) {
            last_crypto_generation = generation;
            camera_holder->force_mpp_keyframe(1);
          }
        }
        this->on_video_data(stream_index, fragmented_video_frame);
      };
  std::shared_ptr<CameraStream> stream;
#ifdef OPENHD_ROCKCHIP_MPP_PRESENT
  const auto board_model =
      OHDFilesystemUtil::opt_read_file("/proc/device-tree/model", false);
  const bool cm5_imx708 =
      camera.camera_type == X_CAM_TYPE_ROCK_3_IMX708 &&
      camera_holder->get_settings().rockchip_impl == ROCKCHIP_IMPL_NATIVE_MPP &&
      board_model && board_model->rfind("Orange Pi CM5", 0) == 0;
#endif
#ifdef OPENHD_NXP_V4L2_PRESENT
  if (camera.requires_orqa_pipeline() ||
      (camera.requires_nxp_imx8_v4l2_pipeline() &&
       camera.camera_type != X_CAM_TYPE_NXP_IMX8_IMX662)) {
    m_console->info("Native NXP V4L2 stream for Camera index:{}",
                    camera.index);
    stream = std::make_shared<NxpV4l2Stream>(camera_holder, frame_cb);
  } else
#endif
#ifdef OPENHD_ROCKCHIP_MPP_PRESENT
  if (cm5_imx708 ||
      camera.uses_zero3w_native_mpp(OHDPlatform::instance().platform_type) ||
      camera.uses_rk356x_native_csi(OHDPlatform::instance().platform_type) ||
#ifdef OPENHD_PICO_MPI_PRESENT
      (camera.requires_rockchip_rv_pipeline() &&
       camera_holder->get_settings().rockchip_impl == ROCKCHIP_IMPL_NATIVE_MPP) ||
#endif
      rockchip_backend == openhd::video::RockchipBackend::NativeMpp) {
    m_console->info("Native Rockchip MPP stream for Camera index:{}",
                    camera.index);
    stream = std::make_shared<CameraProcess>(camera_holder, frame_cb, !m_record_only,
                                              CameraProcess::Backend::Mpp);
  } else
#endif
  if (camera.requires_rpi_libcamera_pipeline() &&
      camera_holder->get_settings().rpi_libcamera_impl ==
          RPI_LIBCAMERA_IMPL_NATIVE) {
    m_console->info("LibcameraAppStream for Camera index:{}", camera.index);
    stream = std::make_shared<CameraProcess>(camera_holder, frame_cb, !m_record_only,
                                              CameraProcess::Backend::Libcamera);
  } else
#ifdef OPENHD_GSTREAMER_PRESENT
  {
    m_console->info("Isolated GStreamer worker for Camera index:{}", camera.index);
    stream = std::make_shared<CameraProcess>(camera_holder, frame_cb, !m_record_only);
  }
#else
  {
    m_console->error("Camera type {} is unavailable (GStreamer disabled)",
                     camera.camera_type);
    return;
  }
#endif
  stream->start_looping();
  m_camera_streams.push_back(stream);
}

std::array<std::vector<openhd::Setting>, 2>
OHDVideoAir::get_all_camera_settings() {
  std::array<std::vector<openhd::Setting>, 2> ret{};
  // On all platforms other than X20 the user (needs) to select the camera
  // type. On X20, we expose the param, but only for read-only / debugging
  for (int i = 0; i < 2; i++) {
    // Changing the cam type is special - it requires a restart of openhd
    // (often also an OS reboot)
    const auto detected = OHDPlatform::instance().is_x21()
                              ? openhd::x21::detect_camera_type()
                              : std::optional<int>{};
    const bool detected_primary = i == 0 && detected &&
        openhd::x21::is_native_csi_type(
            m_generic_settings->get_settings().primary_camera_type);
    auto cb1 = [this, detected_primary](std::string, int value) {
      if (detected_primary)
        return value == m_generic_settings->get_settings().primary_camera_type;
      if (OHDPlatform::instance().is_x20()) return false;
      return x_set_camera_type(true, value);
    };
    auto cb2 = [this](std::string, int value) {
      if (OHDPlatform::instance().is_x20() ||
          OHDPlatform::instance().is_luckfox_pico())
        return false;
      return x_set_camera_type(false, value);
    };
    if (i == 0) {
      ret[0].push_back(openhd::Setting{
          "CAMERA_TYPE",
          openhd::IntSetting{
              m_generic_settings->get_settings().primary_camera_type, cb1}});
    } else {
      ret[1].push_back(openhd::Setting{
          "CAMERA_TYPE",
          openhd::IntSetting{
              m_generic_settings->get_settings().secondary_camera_type, cb2}});
    }
    ret[i].front().metadata=[i, detected_primary, detected] {
      using namespace openhd::camera_registry;
      const auto* platform=find_platform_camera_choices(OHDPlatform::instance().platform_type);
      const auto* manufacturers=i==1 ? kSecondaryManufacturers :
          platform ? platform->manufacturers : kFallbackManufacturers;
      const auto count=i==1 ? kSecondaryManufacturerCount :
          platform ? platform->manufacturer_count : kFallbackManufacturerCount;
      auto choices=nlohmann::json::array(); std::vector<int> seen;
      for (size_t g=0;g<count;++g) for (size_t c=0;c<manufacturers[g].camera_count;++c) {
        const auto& camera=manufacturers[g].cameras[c];
        if (detected_primary && camera.type != *detected) continue;
        if (i==0 ? !is_valid_primary_cam_type(camera.type) : !is_valid_secondary_cam_type(camera.type)) continue;
#ifndef ENABLE_USB_CAMERAS
        if (is_usb_camera(camera.type)) continue;
#endif
        if (std::find(seen.begin(),seen.end(),camera.type)!=seen.end()) continue;
        seen.push_back(camera.type);
        choices.push_back({{"value",camera.type},{"label",camera.label}});
      }
      const bool fixed = detected_primary || OHDPlatform::instance().is_x20() ||
                         (i == 1 && OHDPlatform::instance().is_luckfox_pico());
      return nlohmann::json{{"choices",choices},{"readOnly",fixed},{"enforce",true},
          {"minimum",0},{"maximum",255},{"apply","restart-or-reboot"}};
    };
    // Then add the generic camera settings (there might be none)
    if (i < m_camera_streams.size()) {
      auto settings = m_camera_streams[i]->m_camera_holder->get_all_settings();
      for (auto& setting : settings) {
        if (m_record_only && (setting.id=="HIGH_ENCRYPTION" || setting.id=="STREAMING_E" || setting.id=="AIR_RECORDING_E")) continue;
        ret[i].push_back(setting);
      }
    }
  }
  return ret;
}

std::vector<openhd::Setting> OHDVideoAir::get_generic_settings() {
  std::vector<openhd::Setting> ret;
  ret.push_back(openhd::Setting{"V_AUTO_BITRATE", openhd::IntSetting{
      m_generic_settings->get_settings().auto_link_bitrate ? 1 : 0,
      [this](std::string, int value) {
        if (!openhd::validate_yes_or_no(value)) return false;
        openhd::LinkActionHandler::instance().set_video_auto_bitrate(value != 0);
        return true;
      }}});
  // Only show dual-cam settings if dual-cam is actually used
  const auto n_cameras = static_cast<int>(m_camera_streams.size());
  if (n_cameras > 1) {
    auto cb_switch_primary_and_secondary = [this](std::string, int value) {
      if (!openhd::validate_yes_or_no(value)) return false;
      m_generic_settings->unsafe_get_settings().switch_primary_and_secondary =
          value;
      m_generic_settings->persist();
      // Do nothing, switch requires reboot
      return true;
    };
    ret.push_back(openhd::Setting{
        "V_SWITCH_CAM",
        openhd::IntSetting{
            m_generic_settings->get_settings().switch_primary_and_secondary,
            cb_switch_primary_and_secondary}});
  }
  if (n_cameras > 1) {
    const bool has_ip_camera =
        m_generic_settings->get_settings().primary_camera_type ==
            X_CAM_TYPE_EXTERNAL_IP ||
        m_generic_settings->get_settings().secondary_camera_type ==
            X_CAM_TYPE_EXTERNAL_IP;
    if (has_ip_camera) {
      auto cb = [this](std::string, int value) {
        if (!is_valid_ip_camera_bitrate_mbits(value)) return false;
        m_generic_settings->unsafe_get_settings().ip_camera_bitrate_mbits =
            value;
        m_generic_settings->persist();
        return true;
      };
      ret.push_back(openhd::Setting{
          "V_IP_CAM_MBITS",
          openhd::IntSetting{m_generic_settings->get_settings()
                                 .ip_camera_bitrate_mbits,
                             cb}});
    }
    {
      auto cb = [this](std::string, int value) {
        if (!is_valid_dualcam_primary_video_allocated_bandwidth(value))
          return false;
        m_generic_settings->unsafe_get_settings()
            .dualcam_primary_video_allocated_bandwidth_perc = value;
        m_generic_settings->persist();
        return true;
      };
      ret.push_back(openhd::Setting{
          "V_PRIMARY_PERC",
          openhd::IntSetting{
              m_generic_settings->get_settings()
                  .dualcam_primary_video_allocated_bandwidth_perc,
              cb}});
    }
  }
  if (!OHDPlatform::instance().is_x20()) {
    auto cb_audio = [this](std::string, int value) {
      if (value != 0 && value != OPENHD_AUDIO_DISABLE &&
          value != OPENHD_AUDIO_TEST && value != OPENHD_AUDIO_EXAMPLE) {
        return false;
      }
      m_generic_settings->unsafe_get_settings().enable_audio = value;
      m_generic_settings->persist();
      restart_audio_stream();
      return true;
    };
    ret.push_back(openhd::Setting{
        "AUDIO_ENABLE",
        openhd::IntSetting{m_generic_settings->get_settings().enable_audio,
                           cb_audio}});
#ifdef OPENHD_GSTREAMER_AUDIO_PRESENT
    ret.push_back(openhd::create_read_only_int("AUDIO_EXAMPLE", 1));
#endif

    auto cb_audio_gain = [this](std::string, int value) {
      if (!is_valid_audio_mic_gain_percent(value)) return false;
      m_generic_settings->unsafe_get_settings().audio_mic_gain_percent = value;
      m_generic_settings->persist();
#ifdef OPENHD_GSTREAMER_AUDIO_PRESENT
      std::lock_guard<std::mutex> lock(m_audio_stream_mutex);
      if (m_audio_stream) m_audio_stream->set_mic_gain_percent(value);
#endif
      return true;
    };
    ret.push_back(openhd::Setting{
        "AUDIO_GAIN",
        openhd::IntSetting{
            m_generic_settings->get_settings().audio_mic_gain_percent,
            cb_audio_gain}});

#ifdef OPENHD_GSTREAMER_AUDIO_PRESENT
    auto usb_cards = GstAudioStream::discover_usb_audio_cards();
    auto audio_devices = GstAudioStream::discover_capture_devices();
    m_console->info(
        "Audio detection: {} USB sound cards, {} capture inputs",
        usb_cards.has_value() ? static_cast<int>(usb_cards->size()) : -1,
        audio_devices.size());
    static constexpr std::size_t kMaxPublishedAudioDevices = 8;
    const bool supports_audio_hotplug = OHDPlatform::instance().is_x21();
    struct AudioDeviceCache {
      std::vector<GstAudioStream::DeviceInfo> devices;
      std::optional<std::vector<std::string>> usb_cards;
      std::chrono::steady_clock::time_point refreshed;
    };
    const auto device_cache = std::make_shared<AudioDeviceCache>(
        AudioDeviceCache{std::move(audio_devices), std::move(usb_cards),
                         std::chrono::steady_clock::now()});
    // MAVLink can read every audio parameter together. Reuse one scan for
    // those reads so the count and the device names describe the same inputs.
    const auto audio_inventory = [device_cache, supports_audio_hotplug]()
        -> const AudioDeviceCache& {
      const auto now = std::chrono::steady_clock::now();
      if (supports_audio_hotplug &&
          now - device_cache->refreshed >= std::chrono::seconds(2)) {
        device_cache->devices = GstAudioStream::discover_capture_devices();
        device_cache->usb_cards = GstAudioStream::discover_usb_audio_cards();
        device_cache->refreshed = now;
      }
      return *device_cache;
    };
    const auto usb_count = [audio_inventory]() {
      const auto& cards = audio_inventory().usb_cards;
      return cards ? static_cast<int>(cards->size()) : -1;
    };
    const auto usb_names = [audio_inventory]() {
      std::string names;
      const auto& cards = audio_inventory().usb_cards;
      if (cards) {
        for (const auto& name : *cards) {
          if (!names.empty()) names += ", ";
          names += name;
        }
      }
      return names.substr(0, 128);
    };
    auto usb_count_setting =
        openhd::create_read_only_int("AUDIO_USB_COUNT", usb_count());
    openhd::StringSetting usb_names_setting{
        usb_names(), [](const std::string&, const std::string&) { return false; }};
    if (supports_audio_hotplug) {
      std::get<openhd::IntSetting>(usb_count_setting.setting).get_callback =
          usb_count;
      usb_names_setting.get_callback = usb_names;
    }
    ret.push_back(std::move(usb_count_setting));
    ret.push_back(openhd::Setting{"AUD_USB_NAMES", std::move(usb_names_setting),
                                  nullptr, true});
    const auto device_count = [audio_inventory]() {
      return static_cast<int>(
          std::min(audio_inventory().devices.size(), kMaxPublishedAudioDevices));
    };
    auto count_setting =
        openhd::create_read_only_int("AUDIO_DEV_COUNT", device_count());
    if (supports_audio_hotplug) {
      std::get<openhd::IntSetting>(count_setting.setting).get_callback =
          device_count;
    }
    ret.push_back(std::move(count_setting));
    auto cb_audio_device = [this, audio_inventory](std::string,
                                                  std::string value) {
      if (!value.empty()) {
        const auto& audio_devices = audio_inventory().devices;
        const auto match = std::find_if(
            audio_devices.begin(), audio_devices.end(),
            [&value](const GstAudioStream::DeviceInfo& device) {
              return device.token == value;
            });
        if (match == audio_devices.end()) return false;
      }
      m_generic_settings->unsafe_get_settings().audio_device = std::move(value);
      m_generic_settings->persist();
      restart_audio_stream();
      return true;
    };
    ret.push_back(openhd::Setting{
        "AUDIO_DEVICE",
        openhd::StringSetting{m_generic_settings->get_settings().audio_device,
                              cb_audio_device}});
    // Reserve the slots on X21 so plug and unplug only change parameter
    // values and the existing QOpenHD refresh can fetch the new inventory.
    const std::size_t num_audio_slots =
        supports_audio_hotplug ? kMaxPublishedAudioDevices : device_count();
    for (std::size_t i = 0; i < num_audio_slots; ++i) {
      auto reject_string_change = [](const std::string&, const std::string&) {
        return false;
      };
      const auto description = [audio_inventory, i]() {
        const auto& devices = audio_inventory().devices;
        if (i >= devices.size()) return std::string{};
        return (devices[i].token + "|" + devices[i].display_name).substr(0, 128);
      };
      openhd::StringSetting slot{description(), reject_string_change};
      if (supports_audio_hotplug) slot.get_callback = description;
      ret.push_back(openhd::Setting{"AUD_DEV_" + std::to_string(i),
                                    std::move(slot), nullptr, true});
    }
#endif
  }
  if(m_record_only) ret.erase(std::remove_if(ret.begin(),ret.end(),[](const auto& setting){
    return setting.id.rfind("AUDIO_",0)==0 || setting.id.rfind("AUD_",0)==0 ||
        setting.id=="V_PRIMARY_PERC" || setting.id=="V_IP_CAM_MBITS";
  }),ret.end());
  return ret;
}

void OHDVideoAir::handle_change_bitrate_request(
    openhd::LinkActionHandler::LinkBitrateInformation lb) {
  if (lb.transport != openhd::bandwidth::Transport::Unknown) {
    apply_bandwidth_allocation(lb);
    return;
  }
  if (m_camera_streams.size() == 1) {
    m_camera_streams[0]->handle_change_bitrate_request(lb);
    return;
  }
  if (m_camera_streams.size() == 2) {
    // Use the actual stream order here. It can differ from the persisted
    // primary/secondary order when V_SWITCH_CAM is enabled.
    const bool primary_is_ip =
        m_camera_streams[0]->m_camera_holder->get_camera().camera_type ==
        X_CAM_TYPE_EXTERNAL_IP;
    const bool secondary_is_ip =
        m_camera_streams[1]->m_camera_holder->get_camera().camera_type ==
        X_CAM_TYPE_EXTERNAL_IP;
    const bool plugin_managed_ip_camera =
        openhd::PluginManager::instance().is_plugin_loaded("topotek") ||
        openhd::PluginManager::instance().is_plugin_loaded("siyi");
    if ((primary_is_ip || secondary_is_ip) && !plugin_managed_ip_camera) {
      const int fixed_ip_kbits =
          m_generic_settings->get_settings().ip_camera_bitrate_mbits * 1000;
      const int managed_camera_kbits =
          std::max(1000,
                   lb.recommended_encoder_bitrate_kbits - fixed_ip_kbits);
      if (!primary_is_ip) {
        m_camera_streams[0]->handle_change_bitrate_request(
            {managed_camera_kbits, lb.is_link_capacity_limit});
      }
      if (!secondary_is_ip) {
        m_camera_streams[1]->handle_change_bitrate_request(
            {managed_camera_kbits, lb.is_link_capacity_limit});
      }
      // The IP-camera encoder is unmanaged. Its actual bitrate must be set in
      // the camera WebUI and kept at or below the reserved link budget.
      return;
    }
    // Just split the available bitrate between primary and secondary cam,
    // according to the user's preferences
    const auto primary_perc =
        m_generic_settings->get_settings()
            .dualcam_primary_video_allocated_bandwidth_perc;
    const int bitrate_primary_kbits =
        lb.recommended_encoder_bitrate_kbits * primary_perc / 100;
    const int bitrate_secondary_kbits =
        lb.recommended_encoder_bitrate_kbits - bitrate_primary_kbits;
    openhd::LinkActionHandler::LinkBitrateInformation lb1{
        bitrate_primary_kbits, lb.is_link_capacity_limit};
    openhd::LinkActionHandler::LinkBitrateInformation lb2{
        bitrate_secondary_kbits, lb.is_link_capacity_limit};
    m_camera_streams[0]->handle_change_bitrate_request(lb1);
    m_camera_streams[1]->handle_change_bitrate_request(lb2);
    return;
  }
  m_console->warn("openhd should always have either 1 or 2 cameras");
}

void OHDVideoAir::apply_bandwidth_allocation(openhd::LinkActionHandler::LinkBitrateInformation lb) {
  using namespace openhd::bandwidth;
  std::lock_guard<std::mutex> lock(m_bandwidth_mutex);
  if (!lb.dynamic_enabled || !m_generic_settings->get_settings().auto_link_bitrate) {
    Store::instance().disable(lb.transport);
    for (const auto& stream : m_camera_streams) {
      const auto index = stream->m_camera_holder->get_camera().index;
      if (openhd::LinkActionHandler::instance().get_cam_info(index).supports_variable_bitrate)
        stream->handle_change_bitrate_request({stream->m_camera_holder->get_settings().h26x_bitrate_kbits, true});
    }
    return;
  }
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  const auto transport = lb.transport;
  const auto usage = openhd::link_usage::Registry::instance().latest(openhd::bandwidth::transport_name(transport));
  const auto measured = [&](unsigned category) { return usage ? int((uint64_t(usage->category_bps[category]) + 999) / 1000) : 0; };
  std::vector<Consumer> consumers;
  // Only traffic actually assigned to this transport consumes its reservation.
  consumers.push_back({10, transport, Priority::Essential, Control::Fixed, true, bool(usage), measured(4) + measured(6)});
  consumers.push_back({11, transport, Priority::Media, Control::Fixed, measured(3) + measured(5) > 0, bool(usage), measured(3) + measured(5)});
  const unsigned primary_percent = m_generic_settings->get_settings().dualcam_primary_video_allocated_bandwidth_perc;
  for (unsigned i = 0; i < m_camera_streams.size() && i < 2; ++i) {
    const auto& stream = m_camera_streams[i];
    const auto info = openhd::LinkActionHandler::instance().get_cam_info(i);
    const bool active = m_last_video_frame_ms[i].load() > 0 && now - m_last_video_frame_ms[i].load() < 3000;
    const bool controllable = info.supports_variable_bitrate != 0;
    // The saved manual bitrate does not cap automatic link allocation.
    // It is used only when dynamic bitrate is disabled.
    const auto maximum = stream->m_camera_holder->allocation_limit_kbits(
        transport == Transport::Wave);
    consumers.push_back({i, transport, Priority::Media, controllable ? Control::Dynamic : Control::Fixed,
        active, bool(usage) && measured(i + 1) > 0, measured(i + 1),
        stream->minimum_link_bitrate_kbits(), maximum, i == 0 ? primary_percent : 100 - primary_percent,
        0, i == 0 ? lb.primary_queue_cap_kbits : 0});
  }
  auto snapshot = m_bandwidth_allocator.calculate(transport, lb.recommended_encoder_bitrate_kbits, bool(usage), consumers, now);
  Store::instance().publish(transport, snapshot);
  if (!snapshot.available) return;
  for (unsigned i = 0; i < m_camera_streams.size() && i < 2; ++i) {
    const auto& budget = snapshot.streams[i];
    if (budget.active && budget.controllable)
      m_camera_streams[i]->handle_change_bitrate_request({budget.kbits, true, transport, true, true});
  }
}

void OHDVideoAir::start_stop_forwarding_external_device(
    openhd::ExternalDevice external_device, bool connected) {
  // Native LTE owns the fleet upload. A TCP telemetry client must not create
  // a second RTP upload; Ground remains a telemetry member of the same craft.
  if (!m_native_fleet_address.empty() &&
      external_device.external_device_ip == m_native_fleet_address) return;

  const std::string client_addr = external_device.external_device_ip;
  if (connected) {
    m_primary_video_forwarder->addForwarder(client_addr, 5600);
    m_secondary_video_forwarder->addForwarder(client_addr, 5601);
    m_audio_forwarder->addForwarder(client_addr, 5610);
    m_has_localhost_forwarding_enabled = true;
  } else {
    m_primary_video_forwarder->removeForwarder(client_addr, 5600);
    m_secondary_video_forwarder->removeForwarder(client_addr, 5601);
    m_audio_forwarder->removeForwarder(client_addr, 5610);
    m_has_localhost_forwarding_enabled = !m_primary_video_forwarder->getForwarders().empty();
  }
}

void OHDVideoAir::on_video_data(
    int stream_index,
    const openhd::FragmentedVideoFrame& fragmented_video_frame) {
  if (m_record_only) {
    return;
  }
  // m_console->debug("Got data {}
  // {}",stream_index,fragmented_video_frame.rtp_fragments.size());
  if (!(stream_index == 0 || stream_index == 1)) {
    m_console->debug("Invalid stream index: {}", stream_index);
    return;
  }
  m_last_video_frame_ms[stream_index] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  if (m_link_handle) {
    m_link_handle->transmit_video_data(stream_index, fragmented_video_frame);
  }
  if (m_has_localhost_forwarding_enabled) {
    // m_console->debug("Forwarding {}
    // {}",stream_index,fragmented_video_frame.rtp_fragments.size());
    auto& forwarder = stream_index == 0 ? m_primary_video_forwarder
                                        : m_secondary_video_forwarder;
    // An unresolved USB peer can fill its transmit socket during a burst.
    // Keep that peer from holding up the camera worker and other receivers.
    for (auto& fragment : fragmented_video_frame.rtp_fragments) {
      forwarder->forwardPacketViaUDP(fragment->data(), fragment->size(),
                                     /*nonblocking=*/true);
    }
    if (fragmented_video_frame.dirty_frame) {
      auto fragments =
          make_fragments(fragmented_video_frame.dirty_frame->data(),
                         fragmented_video_frame.dirty_frame->size());
      for (auto& fragment : fragments) {
        forwarder->forwardPacketViaUDP(fragment->data(), fragment->size(),
                                       /*nonblocking=*/true);
      }
    }
  }
}

void OHDVideoAir::on_audio_data(const openhd::AudioPacket& audio_packet) {
  if (m_record_only) {
    return;
  }
  if (m_link_handle) {
    m_link_handle->transmit_audio_data(audio_packet);
  }
  if (m_has_localhost_forwarding_enabled) {
    m_audio_forwarder->forwardPacketViaUDP(audio_packet.data->data(),
                                           audio_packet.data->size());
  }
}

void OHDVideoAir::update_arming_state(bool armed) {
  for (auto& camera : m_camera_streams) {
    camera->handle_update_arming_state(armed);
  }
}

#ifdef ENABLE_USB_CAMERAS
static std::vector<int> x_discover_usb_cameras(int num_usb_cameras) {
  const auto platform = OHDPlatform::instance();
  auto console = openhd::log::get_default();
  const auto discovery_begin = std::chrono::steady_clock::now();
  console->debug("Waiting for usb camera(s)");
  std::vector<DCameras::DiscoveredUSBCamera> usb_cameras;
  while (true) {
    usb_cameras = DCameras::detect_usb_cameras(console, false);
    if (usb_cameras.size() >= num_usb_cameras) {
      break;
    }
    if (std::chrono::steady_clock::now() - discovery_begin >
        std::chrono::seconds(10)) {
      console->warn("Cannot find usb camera(s)");
      break;
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  std::vector<int> ret;
  for (int i = 0; i < num_usb_cameras; i++) {
    if (i < usb_cameras.size()) {
      ret.push_back(usb_cameras[i].v4l2_device_number);
    } else {
      // We didn't find the usb cam - guess it
      const int guess_bus_name = i == 0 ? 0 : 1;
      ret.push_back(guess_bus_name);
    }
  }
  return ret;
}

static int get_num_usb_cameras(const int primary_camera_type,
                               const int secondary_camera_type) {
  int num_usb_cameras = 0;
  if (is_usb_camera(primary_camera_type)) {
    num_usb_cameras++;
  }
  if (is_usb_camera(secondary_camera_type)) {
    num_usb_cameras++;
  }
  return num_usb_cameras;
}
#endif
std::vector<XCamera> OHDVideoAir::discover_cameras() {
  auto platform = OHDPlatform::instance();
  auto global_settings_holder =
      std::make_unique<AirCameraGenericSettingsHolder>();
  auto global_settings = global_settings_holder->get_settings();
  auto console = openhd::log::get_default();

  const int num_active_cameras =
      global_settings.secondary_camera_type == X_CAM_TYPE_DISABLED ? 1 : 2;
#ifdef ENABLE_USB_CAMERAS
  std::vector<int> usb_cam_bus_names;
  const int num_usb_cameras =
      get_num_usb_cameras(global_settings.primary_camera_type,
                          global_settings.secondary_camera_type);
  if (num_usb_cameras > 0) {
    // ONLY usb cameras we need to discover
    usb_cam_bus_names = x_discover_usb_cameras(num_usb_cameras);
  }
  int usb_cameras_offset = 0;
#endif
  std::vector<XCamera> ret;
  for (int i = 0; i < num_active_cameras; i++) {
    auto cam_type = i == 0 ? global_settings.primary_camera_type
                           : global_settings.secondary_camera_type;
    if (is_usb_camera(cam_type)) {
#ifdef ENABLE_USB_CAMERAS
      ret.push_back(
          XCamera{cam_type, i, usb_cam_bus_names[usb_cameras_offset]});
      usb_cameras_offset++;
#else
      console->warn("USB camera type {} is unavailable in this build", cam_type);
      ret.push_back(XCamera{X_CAM_TYPE_DUMMY_SW, i, 0});
#endif
    } else {
      ret.push_back(XCamera{cam_type, i, 0});
    }
  }
  return ret;
}

bool OHDVideoAir::x_set_camera_type(bool primary, int cam_type) {
#ifndef ENABLE_USB_CAMERAS
  if (is_usb_camera(cam_type)) return false;
#endif
  // Validation depends on primary / secondary -we are quite lazy here
  if (primary) {
    if (!is_valid_primary_cam_type(cam_type)) return false;
  } else {
    if (!is_valid_secondary_cam_type(cam_type)) return false;
  }

  bool reboot_required = false;
  const auto& old = m_generic_settings->get_settings();
  const auto& platform = OHDPlatform::instance();
  if (platform.is_luckfox_pico() &&
      (!primary || (cam_type != X_CAM_TYPE_EXTERNAL_IP &&
                    !XCamera{cam_type, 0, 0}.requires_rockchip_rv_pipeline()))) {
    return false;
  }
  const bool ochin = platform.platform_type == X_PLATFORM_TYPE_RADXA_CM3_OCHIN;
  // SysUtils must also remove the previous Zero 3W overlay when leaving CSI.
  const bool zero3w_csi_change =
      platform.is_zero3w() && primary &&
      (XCamera{old.primary_camera_type, 0, 0}.requires_rockchip3_mpp_pipeline() ||
       XCamera{cam_type, 0, 0}.requires_rockchip3_mpp_pipeline());
  const bool rk356x_csi_change =
      primary &&
      (XCamera{old.primary_camera_type, 0, 0}.uses_rk356x_native_csi(platform.platform_type) ||
       XCamera{cam_type, 0, 0}.uses_rk356x_native_csi(platform.platform_type));
  const bool requires_boot_config =
      ochin || zero3w_csi_change || rk356x_csi_change ||
      (primary && ((platform.is_rpi() && is_rpi_csi_camera(cam_type)) ||
                   (platform.is_rock() && is_rock_csi_camera(cam_type))));
  if (requires_boot_config) {
    openhd::log::get_default()->warn(
        "Requesting sysutils camera setup for cam type {}({})", cam_type,
        x_cam_type_to_string(cam_type));
    const auto setup_timeout = ochin || platform.is_zero3w() || rk356x_csi_change
                                   ? std::chrono::seconds(15)
                                   : std::chrono::seconds(2);
    const int first = primary ? cam_type : old.primary_camera_type;
    const int second = primary ? old.secondary_camera_type : cam_type;
    if (!openhd::request_sysutil_camera_setup(
            first, setup_timeout, ochin ? std::optional<int>{second} : std::nullopt)) {
      openhd::log::get_default()->error(
          "Sysutils camera setup request failed for cam type {}", cam_type);
      return false;
    }
    reboot_required = true;
  }

  if (primary) {
    auto& settings = m_generic_settings->unsafe_get_settings();
    settings.primary_camera_type = cam_type;
    if (platform.is_luckfox_pico()) settings.pico_camera_manual = true;
    openhd::LinkActionHandler::instance().set_cam_info_type(0, cam_type);
  } else {
    m_generic_settings->unsafe_get_settings().secondary_camera_type = cam_type;
    openhd::LinkActionHandler::instance().set_cam_info_type(1, cam_type);
  }
  m_generic_settings->persist(false);
  if (reboot_required) {
    openhd::reboot::handle_power_command_async(std::chrono::seconds(1), false);
  } else {
    // Restarting openhd is enough
    openhd::TerminateHelper::instance().terminate_after(
        "CameraType", std::chrono::seconds(1));
  }
  return true;
}
