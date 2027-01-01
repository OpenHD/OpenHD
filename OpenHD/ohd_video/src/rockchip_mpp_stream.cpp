#include "rockchip_mpp_stream.h"

#include "rockchip_hdmi_csi.hpp"

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/media-bus-format.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <rk_mpi.h>
#if __has_include(<rk_mpp_cfg.h>)
#include <rk_mpp_cfg.h>
#elif __has_include(<rk_venc_cfg.h>)
// Older Rockchip MPP releases, including the Luckfox Pico SDK, expose the
// same MppEncCfg API through rk_venc_cfg.h.
#include <rk_venc_cfg.h>
#define OPENHD_LEGACY_MPP_API 1
#else
#error "Rockchip MPP encoder configuration header not found"
#endif
#include <rk_venc_cmd.h>
#include <rk_venc_rc.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "air_recording_helper.hpp"
#include "async_matroska_recorder.h"
#include "matroska_recorder.h"
#include "openhd_platform.h"
#include "openhd_rtp.h"
#include "openhd_spdlog.h"
#include "rockchip_stream_utils.h"
#include "rockchip_slice_input.h"
#include "rockchip_detection_tap.h"
#include "arducam_modes.hpp"
#include "rockchip_isp_controls.hpp"
#include "zero3w_isp_controls.hpp"
#include "ground_ae.hpp"

namespace {
// Reset the ISP input links when returning from HDR readback to online linear.
// Sensor mode controls alone do not remove media links left by RKAIQ.
bool reset_imx662_isp_links() {
  for (int i = 0; i < 32; ++i) {
    const auto node = "/dev/media"+std::to_string(i);
    const int fd = open(node.c_str(),O_RDWR | O_CLOEXEC);
    if (fd < 0) continue;
    media_device_info info{};
    if (ioctl(fd,MEDIA_IOC_DEVICE_INFO,&info) < 0 ||
        std::strncmp(info.driver,"rkisp",5) != 0) { close(fd); continue; }
    uint32_t isp = 0, raw0 = 0, raw2 = 0, cif = 0;
    media_entity_desc entity{}; entity.id = MEDIA_ENT_ID_FLAG_NEXT;
    while (ioctl(fd,MEDIA_IOC_ENUM_ENTITIES,&entity) == 0) {
      const std::string name(entity.name);
      if (name == "rkisp-isp-subdev") isp = entity.id;
      else if (name == "rkisp_rawrd0_m") raw0 = entity.id;
      else if (name == "rkisp_rawrd2_s") raw2 = entity.id;
      else if (name.find("rkcif-mipi-lvds") != std::string::npos) cif = entity.id;
      entity.id |= MEDIA_ENT_ID_FLAG_NEXT;
    }
    bool ok = isp && raw0 && raw2 && cif;
    if (ok) {
      for (const auto source : {raw0,raw2,cif}) {
        media_link_desc link{};
        link.source.entity = source; link.source.index = 0;
        link.sink.entity = isp; link.sink.index = 0;
        link.flags = source == cif ? MEDIA_LNK_FL_ENABLED : 0;
        if (ioctl(fd,MEDIA_IOC_SETUP_LINK,&link) < 0) ok = false;
      }
    }
    close(fd); return ok;
  }
  return false;
}

// Reprepare 3A after changing sensor dimensions/timing so AE uses this mode.
class RkaiqRestart {
 public:
  explicit RkaiqRestart(const std::string& path) : service(path) {
    active = access(service.c_str(), X_OK) == 0;
    if (active) {
      unlink("/run/rkaiq-mode-ready");
      OHDUtil::run_command(service, {"stop"});
    }
  }
  ~RkaiqRestart() {
    if (active) {
      OHDUtil::run_command(service, {"start"});
      if (access("/etc/openhd-rkaiq-mode-policy",F_OK) == 0) {
        for (int i = 0; i < 60 && access("/run/rkaiq-mode-ready",F_OK) != 0; ++i)
          usleep(100000);
      } else usleep(1500000);
    }
  }
 private:
  std::string service;
  bool active = false;
};

constexpr RK_U32 align16(RK_U32 value) { return (value + 15U) & ~15U; }

// The X21B kernel's encoder runtime-PM transition interrupts Pivariety CIF
// capture. Keep VEPU awake before STREAMON and until both DMA users stop.
class X21EncoderPower {
 public:
  bool acquire() {
    std::ifstream input(path);
    if (!(input >> previous)) return false;
    if (previous == "on") return true;
    std::ofstream output(path);
    output << "on";
    output.close();
    changed = !output.fail();
    return changed;
  }
  ~X21EncoderPower() {
    if (changed) {
      std::ofstream output(path);
      output << previous;
    }
  }
 private:
  static constexpr const char* path =
      "/sys/bus/platform/devices/21f40000.rkvenc/power/control";
  std::string previous;
  bool changed = false;
};

int retry_ioctl(int fd, unsigned long request, void* argument) {
  int result;
  do {
    result = ioctl(fd, request, argument);
  } while (result < 0 && errno == EINTR);
  return result;
}

std::string find_v4l2_video(const std::string& name_fragment) {
  for (int index = 0; index < 64; ++index) {
    std::ifstream name_file("/sys/class/video4linux/video" +
                            std::to_string(index) + "/name");
    std::string name;
    std::getline(name_file, name);
    if (name.find(name_fragment) != std::string::npos) {
      return "/dev/video" + std::to_string(index);
    }
  }
  return {};
}

#ifndef MEDIA_BUS_FMT_SGBRG12_1X12
#define MEDIA_BUS_FMT_SGBRG12_1X12 0x300e
#endif

std::string find_v4l2_subdev(const std::string& name_fragment) {
  for (int index = 0; index < 32; ++index) {
    const std::string node = "/dev/v4l-subdev" + std::to_string(index);
    std::ifstream name_file("/sys/class/video4linux/v4l-subdev" +
                            std::to_string(index) + "/name");
    std::string name;
    std::getline(name_file, name);
    if (name.find(name_fragment) != std::string::npos) return node;
  }
  return {};
}

// Bind to the ISP owning this video node. Matching by name alone can use a
// different camera's frame-start events on boards with multiple ISP paths.
int subscribe_isp_frame_start(const std::string& capture_device) {
  namespace fs = std::filesystem;
  const fs::path sys_video = "/sys/class/video4linux";
  std::error_code error;
  const auto parent = fs::canonical(sys_video / fs::path(capture_device).filename() /
                                        "device", error);
  if (error) return -1;

  for (int index = 0; index < 32; ++index) {
    const auto node = "v4l-subdev" + std::to_string(index);
    std::ifstream name_file(sys_video / node / "name");
    std::string name;
    if (!std::getline(name_file, name) || name != "rkisp-isp-subdev") continue;
    if (fs::canonical(sys_video / node / "device", error) != parent || error)
      continue;

    const int fd = open((std::string("/dev/") + node).c_str(),
                        O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    v4l2_event_subscription subscription{};
    subscription.type = V4L2_EVENT_FRAME_SYNC;
    if (retry_ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &subscription) == 0) return fd;
    close(fd);
  }
  return -1;
}

bool set_subdev_format(const std::string& node, uint32_t pad, uint32_t width,
                       uint32_t height, uint32_t code) {
  if (node.empty()) return false;
  const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) return false;
  v4l2_subdev_format format{};
  format.which = V4L2_SUBDEV_FORMAT_ACTIVE;
  format.pad = pad;
  format.format.width = width;
  format.format.height = height;
  format.format.code = code;
  format.format.field = V4L2_FIELD_NONE;
  const bool ok = retry_ioctl(fd, VIDIOC_SUBDEV_S_FMT, &format) == 0;
  close(fd);
  return ok;
}

}  // namespace

class RockchipMppStream::Impl {
 public:
  struct CaptureBuffer {
    void* data = nullptr;
    size_t size = 0;
    int dma_fd = -1;
    MppBuffer imported = nullptr;
  };

  using Clock = std::chrono::steady_clock;
  struct RecordJob {
    Clock::time_point captured;
    Clock::time_point queued;
    uint64_t epoch;
  };
  static constexpr size_t record_slot_count = 3;
  struct TransmitJob {
    MppBuffer input = nullptr;
    std::shared_ptr<const uint8_t> capture;
    size_t capture_bytes = 0;
    Clock::time_point captured;
    std::optional<double> age_ms;
    std::optional<double> frame_start_age_ms;
    bool copied = false;
  };
  // Keep at least two of the four CIF buffers available while TX is stalled.
  static constexpr size_t transmit_slot_count = 2;

  static double elapsed_ms(Clock::time_point begin) {
    return std::chrono::duration<double, std::milli>(Clock::now() - begin)
        .count();
  }

  Impl(RockchipMppStream& owner, std::shared_ptr<spdlog::logger> log,
       bool subframe_requested)
      : owner(owner), log(std::move(log)),
        is_x21(OHDPlatform::instance().is_x21()),
        subframe_enabled(subframe_requested &&
            (is_x21 || (OHDPlatform::instance().is_zero3w() &&
             owner.m_camera_holder->get_settings().streamed_video_format.videoCodec ==
                 VideoCodec::H264))) {
    const auto& settings = owner.m_camera_holder->get_settings();
    bitrate_kbits = settings.h26x_bitrate_kbits;
    requested_bitrate_kbits = settings.h26x_bitrate_kbits;
    qp_min = settings.qp_min;
    qp_max = settings.qp_max;
    orientation = (settings.camera_rotation_degree / 90 << 2) | settings.openhd_flip;
    detection_model = openhd::detection::active_configuration(
        settings.npu_detection, settings.npu_detection_model,
        settings.npu_detection_detector, settings.npu_detection_filter);
    update_recording_snapshot();
    update_debug_snapshot();
    rtp = std::make_shared<openhd::RTPHelper>(
        settings.streamed_video_format.videoCodec == VideoCodec::H265);
    rtp->enable_early_batches();
    rtp->set_out_cb([this](auto fragments) {
      if (!this->owner.m_output_cb || fragments.empty()) return;
      const int loss_percent = debug_packet_loss_percent.load();
      const int keyframe_loss_percent =
          transmitting_keyframe.load() ? debug_keyframe_loss_percent.load() : 0;
      if (loss_percent > 0 || keyframe_loss_percent > 0) {
        fragments.erase(
            std::remove_if(fragments.begin(), fragments.end(),
                           [this, loss_percent,
                            keyframe_loss_percent](const auto&) {
                             bool drop = false;
                             if (loss_percent > 0) {
                               packet_loss_accumulator += loss_percent;
                               if (packet_loss_accumulator >= 100) {
                                 packet_loss_accumulator -= 100;
                                 drop = true;
                               }
                             }
                             if (keyframe_loss_percent > 0) {
                               keyframe_loss_accumulator +=
                                   keyframe_loss_percent;
                               if (keyframe_loss_accumulator >= 100) {
                                 keyframe_loss_accumulator -= 100;
                                 drop = true;
                               }
                             }
                             return drop;
                           }),
            fragments.end());
        if (fragments.empty()) return;
      }
      const auto& s = this->owner.m_camera_holder->get_settings();
      openhd::FragmentedVideoFrame frame{std::move(fragments),
                                         current_capture_time,
                                         s.enable_ultra_secure_encryption,
                                         nullptr,
                                         intra_refresh_enabled,
                                         transmitting_keyframe.load(),
                                         subframe_enabled || rtp->split_picture()};
      frame.first_encoded_output = pending_handoff_timestamp;
      pending_handoff_timestamp = {};
      const auto output_begin = Clock::now();
      this->owner.m_output_cb(this->owner.m_camera_holder->get_camera().index,
                              frame);
      output_callback_latency.add(elapsed_ms(output_begin));
    });
  }

  ~Impl() { stop(); }

  bool init_mpp(const VideoFormat& f) {
    const auto& s = owner.m_camera_holder->get_settings();
    width = f.width;
    height = f.height;
    const auto& camera = owner.m_camera_holder->get_camera();
    configured_fps = f.framerate;
    configured_readout_mode = s.rk_readout_mode;
    hor_stride = align16(width);
    const bool zero3w_mpp =
        camera.uses_zero3w_native_mpp(OHDPlatform::instance().platform_type);
    ver_stride = align16(height);
    if (zero3w_mpp && dma_layout_compatible_for_native_output()) {
      // On an in-place switch capture is already open and its pitch is known.
      ver_stride = capture_uv_offset / capture_stride;
    }
    coding = f.videoCodec == VideoCodec::H265 ? MPP_VIDEO_CodingHEVC
                                               : MPP_VIDEO_CodingAVC;
    if (mpp_create(&ctx, &mpi) || mpp_init(ctx, MPP_CTX_ENC, coding)) {
      log->error("Cannot initialize native Rockchip MPP encoder");
      return false;
    }
    // Bound both input and output waits when the encoder stalls.
    // A timeout is fatal to this stream: its input may still be in use.
    if (!set_encoder_timeouts(ctx, mpi)) return false;
    if (mpp_enc_cfg_init(&cfg) || mpi->control(ctx, MPP_ENC_GET_CFG, cfg)) {
      log->error("Cannot allocate native MPP encoder configuration");
      return false;
    }
    mpp_enc_cfg_set_s32(cfg, "codec:type", coding);
    mpp_enc_cfg_set_s32(cfg, "prep:width", width);
    mpp_enc_cfg_set_s32(cfg, "prep:height", height);
    mpp_enc_cfg_set_s32(cfg, "prep:hor_stride", hor_stride);
    mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", ver_stride);
    mpp_enc_cfg_set_s32(cfg, "prep:format", MPP_FMT_YUV420SP);
    if (owner.m_camera_holder->get_camera().camera_type == X_CAM_TYPE_LUCKFOX_AURA_IMX662) {
      // ISP35 CSM emits full-range BT.601; signal the same interpretation to decoders.
      mpp_enc_cfg_set_s32(cfg, "prep:range", MPP_FRAME_RANGE_JPEG);
      mpp_enc_cfg_set_s32(cfg, "prep:range_out", MPP_FRAME_RANGE_JPEG);
      mpp_enc_cfg_set_s32(cfg, "prep:colorspace", MPP_FRAME_SPC_BT470BG);
    }
    const int initial_orientation = orientation.load();
    if (!configure_orientation(cfg, initial_orientation)) return false;
    mpp_enc_cfg_set_s32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_in_flex", 0);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_in_num", f.framerate);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_in_denom", 1);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_out_num", f.framerate);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_out_denom", 1);
    if (!configure_intra_refresh(s)) return false;
    startup_frames = openhd::mpp::live_startup_frames(
        zero3w_mpp, coding == MPP_VIDEO_CodingAVC, width, height,
        configured_fps, bitrate_kbits.load(), live_gop);
    zero3w_avc = zero3w_mpp && coding == MPP_VIDEO_CodingAVC;
    exposure_step = {};
    exposure_limit = false;
    if (coding == MPP_VIDEO_CodingAVC) {
      mpp_enc_cfg_set_s32(cfg, "h264:profile", 100);
      mpp_enc_cfg_set_s32(cfg, "h264:level", 42);
      mpp_enc_cfg_set_s32(cfg, "h264:cabac_en", 1);
    }
    if (zero3w_mpp) {
      mpp_enc_cfg_set_u32(cfg, "rc:max_reenc_times", 0);
      mpp_enc_cfg_set_u32(cfg, "rc:super_mode", 0);
    } else {
      apply_chroma_qp_offset(cfg);
    }
    {
      rtp->abort_access_unit();
      last_slice_delivery.reset();
      const auto blocks_per_slice = openhd::mpp::live_slice_blocks(
          width, height, coding == MPP_VIDEO_CodingHEVC);
      // Slice encoding works independently of the driver's ability to
      // return individual partitions before end-of-image.
      if (mpp_enc_cfg_set_u32(cfg, "split:mode", MPP_ENC_SPLIT_BY_CTU) ||
          mpp_enc_cfg_set_u32(cfg, "split:arg", blocks_per_slice) ||
          (subframe_enabled && mpp_enc_cfg_set_u32(
              cfg, "split:out", MPP_ENC_SPLIT_OUT_LOWDELAY)) ||
          mpp_enc_cfg_set_u32(cfg, "rc:max_reenc_times", 0) ||
          mpp_enc_cfg_set_u32(cfg, "rc:drop_mode", 0) ||
          mpp_enc_cfg_set_u32(cfg, "rc:super_mode", 0)) {
        log->error("MPP rejected live slice settings");
        return false;
      }
      log->info("MPP live slices: {} blocks per slice, early output requested={}",
                blocks_per_slice, subframe_enabled);
    }
    apply_rate_control();
    if (mpi->control(ctx, MPP_ENC_SET_CFG, cfg)) {
      log->error("MPP rejected encoder configuration");
      return false;
    }
    applied_orientation = initial_orientation;
    roi_cfg.number = 0;
    if (s.mpp_center_roi_enable) configure_center_roi();
    const auto buffer_type = static_cast<MppBufferType>(
        MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE);
    if (mpp_buffer_group_get_internal(&group, buffer_type) ||
        mpp_buffer_get(group, &input_buffer,
                       hor_stride * ver_stride * 3 / 2)) {
      log->error("Cannot allocate MPP input buffer");
      return false;
    }
    // Reuse the encoded output buffer for the synchronous RK3566 TX path.
    // The packet is returned by MPP before the next frame is submitted.
    if (zero3w_mpp &&
        mpp_buffer_get(group, &tx_packet_buffer, hor_stride * ver_stride)) {
      log->error("Cannot allocate MPP output buffer");
      return false;
    }
    return true;
  }

  void publish_encoder_format(const VideoFormat& f) {
    const auto cam_index = owner.m_camera_holder->get_camera().index;
    openhd::LinkActionHandler::CamInfo cam_info{
        true,
        static_cast<uint8_t>(cam_index),
        static_cast<uint8_t>(owner.m_camera_holder->get_camera().camera_type),
        CameraStream::CAM_STATUS_STREAMING,
        static_cast<uint8_t>(record_mode.load()),
        static_cast<uint8_t>(video_codec_to_int(f.videoCodec)),
        static_cast<uint16_t>(requested_bitrate_kbits.load()),
        static_cast<uint16_t>(requested_bitrate_kbits.load()),
        static_cast<uint8_t>(std::min(255, live_gop)),
        static_cast<uint16_t>(width), static_cast<uint16_t>(height),
        static_cast<uint16_t>(f.framerate), 0, 0, 0,
        static_cast<uint8_t>(qp_max.load()),
        static_cast<uint8_t>(qp_min.load())};
    openhd::LinkActionHandler::instance().set_cam_info(cam_index, cam_info);
    openhd::LinkActionHandler::instance().set_cam_info_supports_variable_bitrate(
        cam_index, true);
  }

  bool init_record_encoder() {
    const auto& f = owner.m_camera_holder->get_settings().streamed_video_format;
    if (mpp_create(&record_ctx, &record_mpi) ||
        mpp_init(record_ctx, MPP_CTX_ENC, coding) ||
        mpp_enc_cfg_init(&record_cfg) ||
        record_mpi->control(record_ctx, MPP_ENC_GET_CFG, record_cfg)) {
      log->error("Cannot initialize the high-quality MPP recording channel");
      destroy_record_encoder();
      return false;
    }
    if (!set_encoder_timeouts(record_ctx, record_mpi)) {
      destroy_record_encoder();
      return false;
    }
    mpp_enc_cfg_set_s32(record_cfg, "codec:type", coding);
    mpp_enc_cfg_set_s32(record_cfg, "prep:width", width);
    mpp_enc_cfg_set_s32(record_cfg, "prep:height", height);
    mpp_enc_cfg_set_s32(record_cfg, "prep:hor_stride", hor_stride);
    mpp_enc_cfg_set_s32(record_cfg, "prep:ver_stride", ver_stride);
    mpp_enc_cfg_set_s32(record_cfg, "prep:format", MPP_FMT_YUV420SP);
    const int initial_orientation = orientation.load();
    if (!configure_orientation(record_cfg, initial_orientation)) {
      destroy_record_encoder();
      return false;
    }
    if (owner.m_camera_holder->get_camera().camera_type == X_CAM_TYPE_LUCKFOX_AURA_IMX662) {
      mpp_enc_cfg_set_s32(record_cfg, "prep:range", MPP_FRAME_RANGE_JPEG);
      mpp_enc_cfg_set_s32(record_cfg, "prep:range_out", MPP_FRAME_RANGE_JPEG);
      mpp_enc_cfg_set_s32(record_cfg, "prep:colorspace", MPP_FRAME_SPC_BT470BG);
    }
    mpp_enc_cfg_set_s32(record_cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    mpp_enc_cfg_set_s32(record_cfg, "rc:fps_in_flex", 0);
    mpp_enc_cfg_set_s32(record_cfg, "rc:fps_in_num", f.framerate);
    mpp_enc_cfg_set_s32(record_cfg, "rc:fps_in_denom", 1);
    mpp_enc_cfg_set_s32(record_cfg, "rc:fps_out_flex", 0);
    mpp_enc_cfg_set_s32(record_cfg, "rc:fps_out_num", f.framerate);
    mpp_enc_cfg_set_s32(record_cfg, "rc:fps_out_denom", 1);
    mpp_enc_cfg_set_s32(record_cfg, "rc:gop",
                        std::max(1, f.framerate * 2));
    if (coding == MPP_VIDEO_CodingAVC) {
      mpp_enc_cfg_set_s32(record_cfg, "h264:profile", 100);
      mpp_enc_cfg_set_s32(record_cfg, "h264:level", 42);
      mpp_enc_cfg_set_s32(record_cfg, "h264:cabac_en", 1);
    }
    apply_chroma_qp_offset(record_cfg);
    apply_record_rate_control();
    if (record_mpi->control(record_ctx, MPP_ENC_SET_CFG, record_cfg)) {
      log->error("MPP rejected the recording-channel configuration");
      destroy_record_encoder();
      return false;
    }
    recorded_orientation = initial_orientation;
    return true;
  }

  bool configure_orientation(MppEncCfg target, int value) {
    const bool horizontal = value & 1;
    const bool vertical = value & 2;
    // MPP mirrors horizontally. A vertical flip is a half turn plus that
    // mirror; both flips therefore reduce to a half turn without a mirror.
    const int rotation = ((value >> 2) + (vertical ? 2 : 0)) & 3;
    if (mpp_enc_cfg_set_s32(target, "prep:rotation", rotation) ||
        mpp_enc_cfg_set_s32(target, "prep:mirroring", horizontal != vertical)) {
      log->error("MPP does not support requested rotation/mirroring");
      return false;
    }
    return true;
  }

  bool set_encoder_timeouts(MppCtx encoder_ctx, MppApi* encoder_mpi) {
    RK_S64 timeout_ms = 250;
    if (encoder_mpi->control(encoder_ctx, MPP_SET_INPUT_TIMEOUT, &timeout_ms) ||
        encoder_mpi->control(encoder_ctx, MPP_SET_OUTPUT_TIMEOUT,
                             &timeout_ms)) {
      log->error("MPP rejected bounded encoder timeouts");
      return false;
    }
    return true;
  }

  void apply_chroma_qp_offset(MppEncCfg target) {
    const char* cb = coding == MPP_VIDEO_CodingHEVC ? "h265:cb_qp_offset"
                                                    : "h264:cb_qp_offset";
    const char* cr = coding == MPP_VIDEO_CodingHEVC ? "h265:cr_qp_offset"
                                                    : "h264:cr_qp_offset";
    mpp_enc_cfg_set_s32(target, cb, -6);
    mpp_enc_cfg_set_s32(target, cr, -6);
  }

  bool configure_intra_refresh(const CameraSettings& settings) {
    const bool columns = settings.mpp_intra_refresh_mode == 1;
    const int extent = columns ? width : height;
    const auto refresh = openhd::mpp::intra_refresh_plan(
        extent, coding == MPP_VIDEO_CodingHEVC,
        settings.mpp_intra_refresh_num);
    live_gop = refresh.gop;
    // Keep scheduled IDRs for receivers that only join on a keyframe.
    // Refresh-aware AVC receivers can instead join on the repeated SPS,
    // PPS and recovery point. Explicit requests still work in either mode.
    const char* periodic = std::getenv("OPENHD_MPP_PERIODIC_IDR");
    const bool refresh_only = coding == MPP_VIDEO_CodingAVC && periodic &&
                              std::strcmp(periodic, "0") == 0;
    recovery.reset(refresh.idr_period, settings.streamed_video_format.framerate,
                   !refresh_only);
    if (refresh_only) log->info("MPP live AVC periodic IDR disabled");
    // Avoid preferentially spending the live stream's budget on IDR frames.
    if (mpp_enc_cfg_set_s32(cfg, "rc:qp_ip", 0) != MPP_OK)
      log->warn("MPP does not support adjusting the live IDR QP delta");
    if (mpp_enc_cfg_set_s32(cfg, "rc:refresh_mode", columns) ||
        mpp_enc_cfg_set_s32(cfg, "rc:refresh_num", refresh.units) ||
        mpp_enc_cfg_set_s32(cfg, "rc:refresh_en", 1)) {
      log->error("MPP does not accept native intra-refresh controls");
      return false;
    }
    log->info("MPP intra refresh: {} {} per frame, {} frames per sweep, "
              "recovery point every {} frames",
              refresh.units, columns ? "columns" : "rows", refresh.sweep_frames, live_gop);
    return mpp_enc_cfg_set_s32(cfg, "rc:gop", live_gop) == MPP_OK;
  }

  void set_live_p_min(int minimum, int maximum) {
    const int p_min = openhd::mpp::live_p_qp_min(
        startup_frames || exposure_limit, minimum, maximum);
    if (mpp_enc_cfg_set_s32(cfg, "rc:qp_min", p_min))
      log->warn("MPP rejected live P minimum QP {}", p_min);
  }

  void apply_rate_control() {
    const int bps = std::max(1000, bitrate_kbits.load()) * 1000;
    // RV1126's MPP rate controller otherwise keeps its default three-second
    // statistics window, which makes interactive bitrate changes appear to be
    // ignored for simple synthetic scenes.
    mpp_enc_cfg_set_s32(cfg, "rc:stats_time", 1);
    mpp_enc_cfg_set_s32(cfg, "rc:drop_mode", 0);
    mpp_enc_cfg_set_s32(cfg, "rc:bps_target", bps);
    mpp_enc_cfg_set_s32(cfg, "rc:bps_min", bps * 9 / 10);
    mpp_enc_cfg_set_s32(cfg, "rc:bps_max", bps * 11 / 10);
    mpp_enc_cfg_set_s32(cfg, "rc:qp_init", -1);
    const int minimum = qp_min.load(), maximum = qp_max.load();
    const int idr_min = openhd::mpp::live_idr_qp_min(
        coding == MPP_VIDEO_CodingAVC, width, height, configured_fps,
        bps / 1000, minimum, maximum);
    set_live_p_min(minimum, maximum);
    mpp_enc_cfg_set_s32(cfg, "rc:qp_max", maximum);
    if (mpp_enc_cfg_set_s32(cfg, "rc:qp_min_i", idr_min))
      log->warn("MPP rejected live IDR minimum QP {}", idr_min);
    mpp_enc_cfg_set_s32(cfg, "rc:qp_max_i", maximum);
  }

  void apply_record_rate_control() {
    const int bps = std::max(5000, record_bitrate_kbits.load()) * 1000;
    mpp_enc_cfg_set_s32(record_cfg, "rc:stats_time", 1);
    mpp_enc_cfg_set_s32(record_cfg, "rc:drop_mode", 0);
    mpp_enc_cfg_set_s32(record_cfg, "rc:bps_target", bps);
    mpp_enc_cfg_set_s32(record_cfg, "rc:bps_min", bps * 9 / 10);
    mpp_enc_cfg_set_s32(record_cfg, "rc:bps_max", bps);
    mpp_enc_cfg_set_s32(record_cfg, "rc:qp_init", -1);
    mpp_enc_cfg_set_s32(record_cfg, "rc:qp_min", record_qp_min.load());
    mpp_enc_cfg_set_s32(record_cfg, "rc:qp_max", record_qp_max.load());
    mpp_enc_cfg_set_s32(record_cfg, "rc:qp_min_i", record_qp_min.load());
    mpp_enc_cfg_set_s32(record_cfg, "rc:qp_max_i", record_qp_max.load());
  }

  void load_codec_header(bool announce) {
    MppBuffer packet_buffer = nullptr;
    MppPacket packet = nullptr;
    const size_t size = std::max<size_t>(width * height, 64 * 1024);
    if (mpp_buffer_get(group, &packet_buffer, size)) return;
    if (mpp_packet_init_with_buffer(&packet, packet_buffer)) {
      mpp_buffer_put(packet_buffer);
      return;
    }
    mpp_packet_set_length(packet, 0);
    if (!mpi->control(ctx, MPP_ENC_GET_HDR_SYNC, packet)) {
      const auto* data = static_cast<const uint8_t*>(mpp_packet_get_pos(packet));
      const auto length = mpp_packet_get_length(packet);
      if (data && length) {
        codec_header.assign(data, data + length);
        if (announce) rtp->feed_multiple_nalu(data, static_cast<int>(length));
      }
    }
    mpp_packet_deinit(&packet);
    mpp_buffer_put(packet_buffer);
  }

  bool setup_record_file() {
    const auto& f = owner.m_camera_holder->get_settings().streamed_video_format;
    record_muxer.open(
        [] { return openhd::video::create_unused_recording_filename(".mkv"); },
        f.videoCodec == VideoCodec::H265, width, height, f.framerate,
        [this](const std::string& filename) {
          log->info("High-quality MPP recording started: {} kbit/s, QP {}-{}, {}",
                    record_bitrate_kbits.load(), record_qp_min.load(),
                    record_qp_max.load(), filename);
        },
        [this](const AsyncMatroskaRecorder::Completion& completed) {
          diagnostic_record_bytes += completed.bytes;
          ++diagnostic_record_frames;
          if (completed.keyframe) ++diagnostic_record_keyframes;
          recording_has_output = true;
          recording_writer_queue_latency.add(std::chrono::duration<double, std::milli>(
              completed.write_begin - completed.queued).count());
          recording_write_latency.add(std::chrono::duration<double, std::milli>(
              completed.finished - completed.write_begin).count());
          recording_total_latency.add(std::chrono::duration<double, std::milli>(
              completed.finished - completed.captured).count());
        });
    return true;
  }

  void emit_record_codec_header() {
    record_header.clear();
    MppBuffer packet_buffer = nullptr;
    MppPacket packet = nullptr;
    const size_t size = std::max<size_t>(width * height, 64 * 1024);
    if (mpp_buffer_get(group, &packet_buffer, size) ||
        mpp_packet_init_with_buffer(&packet, packet_buffer)) return;
    mpp_packet_set_length(packet, 0);
    if (!record_mpi->control(record_ctx, MPP_ENC_GET_HDR_SYNC, packet)) {
      const auto* data = static_cast<const uint8_t*>(mpp_packet_get_pos(packet));
      const auto length = mpp_packet_get_length(packet);
      if (data && length) record_header.assign(data, data + length);
    }
    mpp_packet_deinit(&packet);
    mpp_buffer_put(packet_buffer);
  }

  bool is_keyframe_au(const uint8_t* au, size_t len) const {
    for (size_t i = 0; i + 4 < len; ++i) {
      if (au[i] != 0x00 || au[i + 1] != 0x00) continue;
      size_t nal = 0;
      if (au[i + 2] == 0x01)
        nal = i + 3;
      else if (au[i + 2] == 0x00 && au[i + 3] == 0x01)
        nal = i + 4;
      else
        continue;
      if (nal >= len) break;
      if (coding == MPP_VIDEO_CodingHEVC) {
        const int type = (au[nal] >> 1) & 0x3F;
        if (type >= 16 && type <= 23) return true;
      } else {
        if ((au[nal] & 0x1F) == 5) return true;
      }
    }
    return false;
  }

  bool start_recording() {
    if (record_ctx) return true;
    if (OHDPlatform::instance().is_zero3w() && !hasMountedVideoPartition()) return false;
    if (!init_record_encoder() || !setup_record_file()) {
      stop_recording();
      return false;
    }
    recording_encoder_initialized = true;
    emit_record_codec_header();
    record_time_origin.reset();
    return true;
  }

  void destroy_record_encoder() {
    if (record_ctx) mpp_destroy(record_ctx);
    if (record_cfg) mpp_enc_cfg_deinit(record_cfg);
    record_cfg = nullptr;
    record_ctx = nullptr;
    record_mpi = nullptr;
  }

  void stop_recording() {
    recording_encoder_initialized = false;
    record_muxer.close();
    recording_has_output = false;
    record_au.clear();
    record_header.clear();
    destroy_record_encoder();
  }

  bool recording_requested() const {
    const int mode = record_mode.load();
    return mode == AIR_RECORDING_ON ||
           (mode == AIR_RECORDING_AUTO_ARM_DISARM && armed.load());
  }

  bool configure_x21_imx662() {
    if (access("/usr/bin/x21-imx662-mode", X_OK) != 0) {
      log->error("X21 IMX662 mode helper is missing"); return false;
    }
    const auto& s = owner.m_camera_holder->get_settings();
    const bool cropped = s.rk_readout_mode == 1;
    if (!rk_camera_modes::contains(false, s.rk_readout_mode, capture_width,
                                   capture_height, configured_fps)) return false;
    RkaiqRestart restart_aiq("/etc/init.d/S40rkaiq_3A");
    return OHDUtil::run_command("/usr/bin/x21-imx662-mode",
        {cropped ? "720p" : "full90", std::to_string(s.streamed_video_format.framerate),
         "raw10"}) == 0;
  }

  bool configure_aura_imx662() {
    const int fps = configured_fps;
    const int mode = configured_readout_mode;
    const bool hdr = mode == 2;
    const bool cropped = mode == 1 || (hdr && capture_width == 1280);
    if (!rk_camera_modes::contains(true, mode, capture_width, capture_height, fps)) {
      log->error("Unsupported Aura IMX662 output format");
      return false;
    }
    RkaiqRestart restart_aiq(access("/etc/init.d/S97rkaiq",X_OK) == 0 ?
        "/etc/init.d/S97rkaiq" : "/etc/init.d/S40rkaiq_3A");
    if (!reset_imx662_isp_links()) { log->error("Cannot reset IMX662 ISP media links"); return false; }
    const auto sensor = find_v4l2_subdev("imx662");
    const int fd = open(sensor.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    v4l2_control preset{};
    preset.id = V4L2_CID_USER_BASE + 0x10f2;
    preset.value = hdr ? (cropped ? (fps == 60 ? 73 : 74) : fps == 25 ? 19 : fps == 30 ? 21 : 23) : cropped ? (fps > 120 ? 72 : 71) : 0;
    int preset_result = -1;
    for (int attempt = 0; attempt < 40; ++attempt) {
      preset_result = retry_ioctl(fd, VIDIOC_S_CTRL, &preset);
      if (preset_result == 0 || errno != EBUSY) break;
      usleep(50000); // CIF closes the old HDR receivers asynchronously.
    }
    if (preset_result < 0) {
      log->error("Cannot select IMX662 preset {}: {}",preset.value,std::strerror(errno));
      close(fd); return false;
    }
    const uint32_t sensor_height = cropped ? 752 : hdr ? 1100 : capture_height;
    const uint32_t sensor_width = hdr && !cropped ? 1936 : capture_width;
    const uint32_t requested_code = (cropped || hdr) ? MEDIA_BUS_FMT_SRGGB10_1X10 : MEDIA_BUS_FMT_SRGGB12_1X12;
    if (!set_subdev_format(sensor, 0, sensor_width, sensor_height, requested_code)) { close(fd); return false; }
    v4l2_subdev_frame_interval interval{};
    interval.pad = 0;
    interval.interval.numerator = 1;
    interval.interval.denominator = fps;
    v4l2_subdev_format selected{};
    selected.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    selected.pad = 0;
    const bool sensor_ok = retry_ioctl(fd, VIDIOC_SUBDEV_S_FRAME_INTERVAL, &interval) == 0 &&
        retry_ioctl(fd, VIDIOC_SUBDEV_G_FMT, &selected) == 0;
    close(fd);
    if (!sensor_ok || selected.format.width != sensor_width || selected.format.height != sensor_height) {
      log->error("Cannot select Aura IMX662 sensor timing/format");
      return false;
    }
    // RKAIQ may apply sensor flips; propagate the resulting Bayer order.
    const uint32_t code = selected.format.code;
    const auto dphy = find_v4l2_subdev("rockchip-csi2-dphy0");
    const auto mipi = find_v4l2_subdev("rockchip-mipi-csi2");
    const auto cif = find_v4l2_subdev("rkcif-mipi-lvds");
    const auto isp = find_v4l2_subdev("rkisp-isp-subdev");
    if (!set_subdev_format(dphy, 0, sensor_width, sensor_height, code) ||
        !set_subdev_format(dphy, 1, sensor_width, sensor_height, code) ||
        !set_subdev_format(mipi, 0, sensor_width, sensor_height, code) ||
        !set_subdev_format(mipi, 1, sensor_width, sensor_height, code) ||
        !set_subdev_format(cif, 0, sensor_width, sensor_height, code) ||
        !set_subdev_format(isp, 0, sensor_width, sensor_height, code)) {
      log->error("Cannot configure Aura IMX662 RAW12 media graph");
      return false;
    }
    const int isp_fd = open(isp.c_str(), O_RDWR | O_CLOEXEC);
    if (isp_fd < 0) return false;
    v4l2_subdev_selection crop{};
    crop.which = V4L2_SUBDEV_FORMAT_ACTIVE; crop.pad = 0;
    crop.target = V4L2_SEL_TGT_CROP;
    crop.r.left = hdr && !cropped ? 8 : 0; crop.r.top = cropped ? 16 : hdr ? 8 : 0;
    crop.r.width = capture_width;
    crop.r.height = capture_height;
    const bool crop_ok = retry_ioctl(isp_fd, VIDIOC_SUBDEV_S_SELECTION, &crop) == 0 &&
        crop.r.width == capture_width && crop.r.height == capture_height && crop.r.left == (hdr && !cropped ? 8 : 0) && crop.r.top == (cropped ? 16 : hdr ? 8 : 0);
    if (!set_subdev_format(isp, 2, capture_width, capture_height, MEDIA_BUS_FMT_YUYV8_2X8)) {
      close(isp_fd); return false;
    }
    crop.pad = 2; crop.r.left = 0; crop.r.top = 0;
    const bool output_crop_ok = retry_ioctl(isp_fd, VIDIOC_SUBDEV_S_SELECTION, &crop) == 0;
    close(isp_fd);
    if (!output_crop_ok) return false;
    if (!crop_ok) { log->error("Cannot configure IMX662 ISP output crop"); return false; }
    log->info("Aura IMX662: sensor {}x{} RAW{}, requested {} fps, ISP {}x{}",
              capture_width, sensor_height, (cropped || hdr) ? 10 : 12, fps, capture_width, capture_height);
    return true;
  }

  bool configure_imx415_hfr() {
    const int requested_fps = std::max(
        1, configured_fps);
    if (requested_fps < 60 || capture_width > 1920 || capture_height > 1080) return true;

    const bool use_720p120 = requested_fps >= 100 && capture_width <= 1280 && capture_height <= 720;
    const uint32_t sensor_width = use_720p120 ? 1284 : 1932;
    const uint32_t sensor_height = use_720p120 ? 720 : 1096;
    constexpr uint32_t bus_code = MEDIA_BUS_FMT_SGBRG12_1X12;
    const std::string sensor = find_v4l2_subdev("imx415");
    if (sensor.empty()) return true;

    if (!set_subdev_format(sensor, 0, sensor_width, sensor_height, bus_code)) {
      log->error("Cannot select IMX415 HFR format {}x{} on {}", sensor_width,
                 sensor_height, sensor);
      return false;
    }

    const int sensor_fd = open(sensor.c_str(), O_RDWR | O_CLOEXEC);
    if (sensor_fd < 0) return false;
    v4l2_subdev_frame_interval interval{};
    interval.pad = 0;
    interval.interval.numerator = 1;
    interval.interval.denominator = requested_fps;
    const bool interval_ok =
        retry_ioctl(sensor_fd, VIDIOC_SUBDEV_S_FRAME_INTERVAL, &interval) == 0;
    close(sensor_fd);
    if (!interval_ok) {
      log->error("IMX415 rejected requested rate {} fps: {}", requested_fps,
                 std::strerror(errno));
      return false;
    }

    const std::string dphy = find_v4l2_subdev("rockchip-csi2-dphy0");
    const std::string mipi = find_v4l2_subdev("rockchip-mipi-csi2");
    const std::string cif = find_v4l2_subdev("rkcif-mipi-lvds");
    const std::string isp = find_v4l2_subdev("rkisp-isp-subdev");
    const bool graph_ok =
        set_subdev_format(dphy, 0, sensor_width, sensor_height, bus_code) &&
        set_subdev_format(dphy, 1, sensor_width, sensor_height, bus_code) &&
        set_subdev_format(mipi, 0, sensor_width, sensor_height, bus_code) &&
        set_subdev_format(mipi, 1, sensor_width, sensor_height, bus_code) &&
        set_subdev_format(cif, 0, capture_width, capture_height, bus_code) &&
        set_subdev_format(isp, 0, capture_width, capture_height, bus_code);
    if (!graph_ok) {
      log->error("Cannot configure the RV1126B media graph for IMX415 HFR");
      return false;
    }

    const double actual_fps = interval.interval.numerator
                                  ? static_cast<double>(interval.interval.denominator) /
                                        interval.interval.numerator
                                  : 0.0;
    log->info("IMX415 HFR selected: sensor {}x{} at {:.2f} fps, ISP {}x{}",
              sensor_width, sensor_height, actual_fps, capture_width, capture_height);
    return true;
  }

  bool setup_capture() {
    const auto& camera = owner.m_camera_holder->get_camera();
    if (camera.requires_rockchip1126_mpp_testsrc_pipeline()) {
      synthetic_capture = true;
      synthetic_frame.resize(static_cast<size_t>(width) * height * 3 / 2);
      return true;
    }

    if (camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY) {
      // Pivariety supplies processed UYVY to CIF. Select its actual sensor
      // mode before configuring CIF's NV12 conversion; the ISP is bypassed.
      const auto sensor = find_v4l2_subdev("arducam-pivariety");
      const int fd = open(sensor.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) return false;
      v4l2_subdev_format selected{};
      selected.which = V4L2_SUBDEV_FORMAT_ACTIVE;
      selected.format.width = capture_width;
      selected.format.height = capture_height;
      selected.format.code = MEDIA_BUS_FMT_UYVY8_1X16;
      const bool format_ok =
          retry_ioctl(fd, VIDIOC_SUBDEV_S_FMT, &selected) == 0 &&
          selected.format.width == capture_width && selected.format.height == capture_height;
      const bool links_ok = format_ok &&
          set_subdev_format(find_v4l2_subdev("rockchip-csi2-dphy0"), 0,
                            capture_width, capture_height, selected.format.code) &&
          set_subdev_format(find_v4l2_subdev("rockchip-mipi-csi2"), 0,
                            capture_width, capture_height, selected.format.code);
      // The selector is applied with capture stopped, before FPS/stream-on.
      // Older kernels remain usable in standard mode.
      v4l2_queryctrl hdr_query{}; hdr_query.id = V4L2_CID_WIDE_DYNAMIC_RANGE;
      const bool hdr_supported = retry_ioctl(fd, VIDIOC_QUERYCTRL, &hdr_query) == 0;
      v4l2_control hdr{}; hdr.id = V4L2_CID_WIDE_DYNAMIC_RANGE;
      hdr.value = owner.m_camera_holder->get_settings().arducam_hdr;
      if (hdr.value) {
        // A new kernel defaults to Auto. The manual-only HDR selector must
        // see the persisted exposure mode before it validates the request.
        const auto& values = owner.m_camera_holder->get_settings().arducam_isp;
        auto saved = values.find("ISP_AE_MODE");
        v4l2_control ae{}; ae.id = V4L2_CID_EXPOSURE_AUTO;
        ae.value = saved == values.end() ? V4L2_EXPOSURE_MANUAL : saved->second;
        if (retry_ioctl(fd, VIDIOC_S_CTRL, &ae) < 0) { close(fd); return false; }
      }
      if ((hdr_supported && retry_ioctl(fd, VIDIOC_S_CTRL, &hdr) < 0) ||
          (!hdr_supported && hdr.value)) {
        log->error("Arducam HDR mode rejected by sensor driver");
        close(fd); return false;
      }
      v4l2_queryctrl iq_query{}; iq_query.id = V4L2_CID_EXPOSURE_ABSOLUTE;
      if (retry_ioctl(fd, VIDIOC_QUERYCTRL, &iq_query) == 0 &&
          !arducam_modes::restore_controls(fd, owner.m_camera_holder->get_settings().arducam_isp,
                                          hdr.value != 0)) {
        log->error("Cannot restore Arducam ISP image controls");close(fd);return false;
      }
      // Bridge format changes may propagate back into Pivariety and reset its
      // ISP mode. Apply the requested frame rate after the entire format chain.
      v4l2_subdev_frame_interval interval{};
      interval.interval.numerator = 1;
      interval.interval.denominator = std::max(1, configured_fps);
      const bool fps_set = retry_ioctl(fd, VIDIOC_SUBDEV_S_FRAME_INTERVAL, &interval) == 0;
      const bool fps_ok = fps_set || errno == ENOTTY || errno == EINVAL;
      if (!fps_set) retry_ioctl(fd, VIDIOC_SUBDEV_G_FRAME_INTERVAL, &interval);
      close(fd);
      if (!links_ok || !fps_ok) {
        log->error("Cannot configure detected Arducam Pivariety {}x{}@{}",
                   capture_width, capture_height, configured_fps);
        return false;
      }
      log->info("Detected Arducam Pivariety: {}x{}@{:.2f} via CIF", capture_width,
                capture_height, interval.interval.numerator ?
                static_cast<double>(interval.interval.denominator) /
                    interval.interval.numerator : 0.0);
    }

    if (OHDPlatform::instance().is_x21() && owner.m_camera_holder->has_rk_camera_modes() &&
        !rk_camera_modes::register_driver_present() &&
        !configure_x21_imx662()) return false;
    constexpr auto imx708_mode_helper =
        "/usr/local/libexec/openhd-zero3w-imx708-media";
    if (OHDPlatform::instance().is_zero3w() &&
        camera.camera_type == X_CAM_TYPE_ROCK_3_IMX708 &&
        access(imx708_mode_helper, X_OK) == 0) {
      int result = OHDUtil::run_command(
          imx708_mode_helper, {"--select", std::to_string(configured_fps)});
      if (configured_fps == 30 && result != -1 && WIFEXITED(result) &&
          WEXITSTATUS(result) == 2) {
        // Older images only ship the 60/120 fps helper.
        log->warn("Zero 3W image needs an update for IMX708 capture at 30 fps");
        result = OHDUtil::run_command(imx708_mode_helper, {"--select", "60"});
      }
      if (result != 0) {
        log->error("Could not configure Zero 3W IMX708 sensor readout");
        return false;
      }
    }
    if (OHDPlatform::instance().is_zero3w()) {
      const auto* helper = camera.camera_type == X_CAM_TYPE_ROCK_3_IMX519
                               ? CameraHolder::zero3w_imx519_media_helper
                           : camera.camera_type == X_CAM_TYPE_ROCK_3_IMX462
                               ? CameraHolder::zero3w_imx290_media_helper
                               : nullptr;
      if (helper && access(helper, X_OK) == 0) {
        const std::vector<std::string> check{"--check", std::to_string(configured_fps)};
        if (OHDUtil::run_command(helper, check) != 0) {
          log->info("Applying Zero 3W sensor and ISP mode for {} fps", configured_fps);
          if (OHDUtil::run_command("systemctl", {"restart", "rkaiq_3A.service"}) != 0 ||
              OHDUtil::run_command(helper, check) != 0) {
            log->error("Zero 3W camera was not initialized for {} fps", configured_fps);
            return false;
          }
        }
      }
    }
    std::string capture_device;
    if (camera.is_rock3_radxa_sensor()) {
      const auto* sensor = camera.camera_type == X_CAM_TYPE_ROCK_3_IMX577
                               ? "imx577" : "ar0234";
      if (OHDUtil::run_command("/usr/local/libexec/openhd-rk356x-radxa-media",
                               {"--check", sensor}) != 0) {
        log->error("RK356x {} sensor or ISP initialization failed", sensor);
        return false;
      }
    }
    if (camera.camera_type == X_CAM_TYPE_ZERO3W_IMX415) {
      // The image initializes the binned sensor and ISP together before RKAIQ.
      constexpr auto helper = "/usr/local/libexec/openhd-zero3w-imx415-media";
      if (OHDUtil::run_command(helper, {"--check"}) != 0) {
        log->error("Zero 3W IMX415 was not initialized for 1080p30");
        return false;
      }
    }
    if (camera.camera_type == X_CAM_TYPE_ROCK_3_IMX477 &&
        OHDUtil::run_command(CameraHolder::rk356x_imx477_media_helper,
                             {"--select", std::to_string(configured_fps)}) != 0) {
      log->error("RK356x IMX477 was not initialized for {} fps", configured_fps);
      return false;
    }
    // The X21 routes the HDZero camera's NV12 output through CIF
    // (stream_cif_mipi_id0). The Luckfox Aura and ISP-based cameras (IMX415,
    // VEYE, Arducam) route through rkisp_mainpath.
    if (owner.m_camera_holder->has_rk_camera_modes() &&
        rk_camera_modes::register_driver_present() && !configure_aura_imx662()) return false;
    if (camera.camera_type == X_CAM_TYPE_LUCKFOX_AURA_IMX415) {
      if (!configure_imx415_hfr()) {
        log->warn("IMX415 HFR configuration was not applied; attempting capture");
      }
    }
    if (camera.uses_rockchip_hdmi_csi()) {
      using openhd::rockchip_hdmi_csi::Bridge;
      const auto bridge = camera.camera_type == X_CAM_TYPE_ROCK_3_RK628_HDMI_IN
                              ? Bridge::RadxaRk628
                              : camera.camera_type == X_CAM_TYPE_ROCK_3_HDMI_IN_4LANE
                                    ? Bridge::Toshiba4Lane : Bridge::Toshiba2Lane;
      const auto& input = owner.m_camera_holder->get_settings().streamed_video_format;
      capture_device = openhd::rockchip_hdmi_csi::setup_capture(
          input.width, input.height, input.framerate, bridge);
      if (capture_device.empty()) return false;
    } else if (camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY ||
        camera.camera_type == X_CAM_TYPE_ROCKCHIP_RV1126_CSI ||
        camera.camera_type == X_CAM_TYPE_X21_HDZERO_RUNCAM_NANO_90) {
      capture_device = find_v4l2_video("stream_cif_mipi_id0");
      if (capture_device.empty()) capture_device = find_v4l2_video("rkisp_mainpath");
    } else {
      capture_device = find_v4l2_video("rkisp_mainpath");
      if (capture_device.empty()) capture_device = find_v4l2_video("stream_cif_mipi_id0");
    }
    if (capture_device.empty()) capture_device = "/dev/video0";
    capture_fd =
        open(capture_device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (capture_fd < 0) {
      log->error("Cannot open {}: {}", capture_device, std::strerror(errno));
      return false;
    }
    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    format.fmt.pix_mp.width = capture_width;
    format.fmt.pix_mp.height = capture_height;
    format.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    format.fmt.pix_mp.field = V4L2_FIELD_NONE;
    format.fmt.pix_mp.num_planes = 1;
    if (retry_ioctl(capture_fd, VIDIOC_S_FMT, &format) < 0 ||
        format.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 ||
        format.fmt.pix_mp.width != capture_width ||
        format.fmt.pix_mp.height != capture_height ||
        format.fmt.pix_mp.num_planes != 1) {
      log->error("{} cannot provide NV12 {}x{}: {}", capture_device, capture_width,
                 capture_height, std::strerror(errno));
      return false;
    }

    if (OHDPlatform::instance().is_zero3w() &&
        camera.camera_type == X_CAM_TYPE_ROCK_3_IMX708) {
      // The RKISP mainpath crop survives format and sensor mode changes.
      // Use the entire active ISP input and scale it to the encoder size.
      v4l2_selection crop{};
      crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      crop.target = V4L2_SEL_TGT_CROP_BOUNDS;
      if (retry_ioctl(capture_fd, VIDIOC_G_SELECTION, &crop) < 0 ||
          crop.r.width <= 0 || crop.r.height <= 0) {
        log->error("Cannot read the IMX708 ISP crop bounds");
        return false;
      }
      const auto bounds = crop.r;
      crop.target = V4L2_SEL_TGT_CROP;
      if (retry_ioctl(capture_fd, VIDIOC_S_SELECTION, &crop) < 0 ||
          crop.r.left != bounds.left || crop.r.top != bounds.top ||
          crop.r.width != bounds.width || crop.r.height != bounds.height) {
        log->error("Cannot restore the full IMX708 ISP crop");
        return false;
      }
    } else if (owner.m_camera_holder->has_rk_camera_modes() ||
               camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY) {
      v4l2_selection crop{};
      crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
      crop.target = V4L2_SEL_TGT_CROP;
      crop.r.width = capture_width; crop.r.height = capture_height;
      if (retry_ioctl(capture_fd, VIDIOC_S_SELECTION, &crop) < 0 ||
          crop.r.width != capture_width || crop.r.height != capture_height) {
        log->error("Cannot reset ISP output crop for selected mode"); return false;
      }
      // CIF calculates bytesperline/sizeimage from its current crop. Reapply
      // the format after changing that crop before deriving the DMA layout.
      if (camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY &&
          (retry_ioctl(capture_fd, VIDIOC_S_FMT, &format) < 0 ||
           format.fmt.pix_mp.width != capture_width ||
           format.fmt.pix_mp.height != capture_height)) {
        log->error("Cannot refresh CIF buffer layout after crop change");
        return false;
      }
    }
    // Ask the processed-frame capture node for the configured stream rate.
    // Sensor-specific mode selection belongs to the sensor's own driver.
    const int requested_fps = std::max(
        1, configured_fps);
    v4l2_streamparm streamparm{};
    streamparm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    streamparm.parm.capture.timeperframe.numerator = 1;
    streamparm.parm.capture.timeperframe.denominator = requested_fps;
    if (retry_ioctl(capture_fd, VIDIOC_S_PARM, &streamparm) < 0) {
      log->warn("{} rejected requested capture rate {} fps: {}", capture_device,
                requested_fps, std::strerror(errno));
    } else {
      const auto& actual = streamparm.parm.capture.timeperframe;
      const double actual_fps = actual.numerator
                                    ? static_cast<double>(actual.denominator) /
                                          actual.numerator
                                    : 0.0;
      log->info("{} capture rate requested {} fps, selected {:.2f} fps",
                capture_device, requested_fps, actual_fps);
    }
    capture_num_planes = format.fmt.pix_mp.num_planes;
    if (capture_num_planes < 1 || capture_num_planes > VIDEO_MAX_PLANES) {
      log->error("{} reported unsupported plane count {}", capture_device,
                 capture_num_planes);
      return false;
    }

    capture_stride = std::max<uint32_t>(format.fmt.pix_mp.plane_fmt[0].bytesperline,
                                        capture_width);
    // The driver's luma height can include padding (e.g. 540 -> 544).
    // Derive the UV plane offset from sizeimage, falling back to 16-row alignment.
    const uint32_t sizeimage = format.fmt.pix_mp.plane_fmt[0].sizeimage;
    uint32_t luma_rows =
        sizeimage ? (sizeimage / capture_stride) * 2 / 3 : align16(capture_height);
    if (luma_rows < capture_height) luma_rows = align16(capture_height);
    capture_uv_offset = static_cast<size_t>(capture_stride) * luma_rows;
    const bool zero3w_mpp =
        camera.uses_zero3w_native_mpp(OHDPlatform::instance().platform_type);
    if ((zero3w_mpp ||
         ((owner.m_camera_holder->has_rk_camera_modes() ||
           camera.camera_type == X_CAM_TYPE_X21_ARDUCAM_PIVARIETY) &&
          coding == MPP_VIDEO_CodingAVC)) &&
        capture_width == width && capture_height == height &&
        capture_stride == hor_stride && luma_rows >= height && luma_rows <= align16(height)) {
      // VEPU511 uses the frame's real vertical stride to locate UV. A 1080-row
      // ISP buffer need not be copied into an artificial 1088-row allocation.
      const auto previous_stride = ver_stride;
      ver_stride = luma_rows;
      mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", ver_stride);
      if (mpi->control(ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) {
        ver_stride = previous_stride;
        mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", ver_stride);
        if (mpi->control(ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) return false;
      } else log->info("MPP uses native capture vertical stride {}",ver_stride);
    }

    v4l2_requestbuffers request{};
    // Keep ISP buffers queued while the transmit worker holds DMA leases.
    request.count = zero3w_mpp ? 4 + transmit_slot_count : 4;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    request.memory = V4L2_MEMORY_MMAP;
    if (retry_ioctl(capture_fd, VIDIOC_REQBUFS, &request) < 0 ||
        request.count < 2) {
      log->error("Cannot allocate V4L2 capture buffers: {}",
                 std::strerror(errno));
      return false;
    }
    capture_buffers.resize(request.count);
    for (uint32_t index = 0; index < request.count; ++index) {
      v4l2_buffer buffer{};
      v4l2_plane planes[VIDEO_MAX_PLANES]{};
      buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
      buffer.memory = V4L2_MEMORY_MMAP;
      buffer.index = index;
      buffer.m.planes = planes;
      buffer.length = capture_num_planes;
      if (retry_ioctl(capture_fd, VIDIOC_QUERYBUF, &buffer) < 0) return false;
      capture_buffers[index].size = planes[0].length;
      capture_buffers[index].data =
          mmap(nullptr, planes[0].length, PROT_READ | PROT_WRITE, MAP_SHARED,
               capture_fd, planes[0].m.mem_offset);
      if (capture_buffers[index].data == MAP_FAILED) return false;
      // Import only an identical NV12 memory layout. The copy fallback handles
      // driver-specific padding and debug noise without modifying capture data.
      if (!force_copy && (dma_layout_compatible() ||
                         (zero3w_mpp && capture_stride == align16(capture_width) &&
                          luma_rows >= capture_height &&
                          luma_rows <= align16(capture_height)))) {
        v4l2_exportbuffer exported{};
        exported.type = request.type;
        exported.index = index;
        exported.plane = 0;
        exported.flags = O_CLOEXEC;
        if (retry_ioctl(capture_fd, VIDIOC_EXPBUF, &exported) == 0) {
          auto& capture = capture_buffers[index];
          capture.dma_fd = exported.fd;
          MppBufferInfo info{};
          info.type = MPP_BUFFER_TYPE_EXT_DMA;
          info.fd = exported.fd;
          info.size = capture.size;
          if (mpp_buffer_import(&capture.imported, &info) != MPP_OK) {
            if (capture.imported) mpp_buffer_put(capture.imported);
            capture.imported = nullptr;
            close(capture.dma_fd);
            capture.dma_fd = -1;
          }
        }
      }
      if (retry_ioctl(capture_fd, VIDIOC_QBUF, &buffer) < 0) return false;
    }
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (retry_ioctl(capture_fd, VIDIOC_STREAMON, &type) < 0) {
      log->error("Cannot start V4L2 capture: {}", std::strerror(errno));
      return false;
    }
    capture_streaming = true;
    frame_sync_fd = subscribe_isp_frame_start(capture_device);
    if (frame_sync_fd >= 0)
      log->info("Measuring capture from the ISP frame-start event on {}", capture_device);
    const auto& platform = OHDPlatform::instance();
    const bool imx477 = camera.uses_rk356x_imx477(platform.platform_type);
    if (camera.index == 0 && (imx477 || (platform.is_zero3w() &&
        camera.camera_type == X_CAM_TYPE_ROCK_3_IMX462))) {
      const auto& saved = owner.m_camera_holder->get_settings().rockchip_isp;
      std::map<std::string, int> isp_settings;
      for (const auto& control : zero3w_isp::controls) {
        const auto value = saved.find(control.id);
        if (value != saved.end()) isp_settings.insert(*value);
      }
      const auto* profile = imx477 ? zero3w_isp::imx477_profile : zero3w_isp::imx462_profile;
      if (!zero3w_isp::apply(profile, isp_settings)) {
        log->warn("Cannot restore {} ISP settings", camera.cam_type_as_verbose_string());
      }
    } else if (camera.index == 0 && camera.camera_type != X_CAM_TYPE_X21_ARDUCAM_PIVARIETY) {
      const auto& saved = owner.m_camera_holder->get_settings().rockchip_isp;
      for (const auto& control : rockchip_isp::controls) {
        const auto value = saved.find(control.param);
        if (value != saved.end() &&
            !rockchip_isp::access_control(control, capture_height, value->second)) {
          log->warn("Cannot restore Rockchip camera setting {}", control.param);
        }
      }
    }
    return true;
  }

  void fill_synthetic_frame(uint64_t frame_index) {
    auto* y = synthetic_frame.data();
    auto* uv = y + static_cast<size_t>(width) * height;
    for (RK_U32 row = 0; row < height; ++row) {
      for (RK_U32 column = 0; column < width; ++column) {
        const bool bar = ((column + frame_index * 4) / 64) % 2;
        y[static_cast<size_t>(row) * width + column] =
            static_cast<uint8_t>((row * 180 / std::max<RK_U32>(1, height)) +
                                 (bar ? 48 : 16));
      }
    }
    for (RK_U32 row = 0; row < height / 2; ++row) {
      for (RK_U32 column = 0; column < width; column += 2) {
        uv[static_cast<size_t>(row) * width + column] =
            static_cast<uint8_t>(96 + (frame_index / 2) % 64);
        uv[static_cast<size_t>(row) * width + column + 1] =
            static_cast<uint8_t>(160 - (frame_index / 3) % 64);
      }
    }
  }

  uint32_t next_noise_random() {
    noise_prng ^= noise_prng << 13;
    noise_prng ^= noise_prng >> 17;
    noise_prng ^= noise_prng << 5;
    return noise_prng;
  }

  void add_noise(uint8_t* destination) {
    const int strength = debug_noise_percent.load();
    if (!destination || strength <= 0) return;
    const int amplitude = std::max(1, strength * 64 / 100);
    auto alter = [this, amplitude](uint8_t value) {
      const int delta = static_cast<int>(next_noise_random() %
                                         (amplitude * 2 + 1)) - amplitude;
      return static_cast<uint8_t>(std::clamp<int>(value + delta, 0, 255));
    };
    for (RK_U32 row = 0; row < height; ++row) {
      auto* line = destination + row * hor_stride;
      for (RK_U32 column = 0; column < width; ++column)
        line[column] = alter(line[column]);
    }
    auto* uv = destination + hor_stride * ver_stride;
    for (RK_U32 row = 0; row < height / 2; ++row) {
      auto* line = uv + row * hor_stride;
      for (RK_U32 column = 0; column < width; ++column)
        line[column] = alter(line[column]);
    }
  }

  void update_bitrate_sweep() {
    if (!debug_bitrate_sweep.load()) return;
    const int minimum = debug_bitrate_min_kbits.load();
    const int maximum = std::max(minimum, debug_bitrate_max_kbits.load());
    const int period_ms =
        std::max(2, debug_bitrate_period_seconds.load()) * 1000;
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    const auto elapsed_ms = now_ms - sweep_epoch_ms.load();
    const double phase = static_cast<double>(elapsed_ms % period_ms) / period_ms;
    const double triangle = phase < 0.5 ? phase * 2.0 : (1.0 - phase) * 2.0;
    int target = minimum + static_cast<int>((maximum - minimum) * triangle);
    target = ((target + 50) / 100) * 100;
    if (target != bitrate_kbits.load()) {
      bitrate_kbits = target;
      rate_dirty = true;
    }
  }

  void sample_ground(const CaptureBuffer& buffer, size_t offset, size_t bytes) {
    if (!ground_ae_sampling || Clock::now() < next_ground_sample) return;
    next_ground_sample = Clock::now() + std::chrono::milliseconds(100);
    dma_buf_sync sync{};
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
    if (buffer.dma_fd < 0 || ioctl(buffer.dma_fd, DMA_BUF_IOCTL_SYNC, &sync) < 0)
      return;
    const int luma = openhd::ground_ae::meter(
        static_cast<const uint8_t*>(buffer.data) + offset, bytes,
        capture_stride, capture_width, capture_height, orientation.load());
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    if (ioctl(buffer.dma_fd, DMA_BUF_IOCTL_SYNC, &sync) == 0)
      ground_luma = luma;
  }

  void start_ground_ae() {
    if (owner.m_camera_holder->get_camera().camera_type !=
        X_CAM_TYPE_X21_ARDUCAM_PIVARIETY) return;
    const auto node = arducam_modes::sensor_node();
    const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    v4l2_queryctrl query{};
    query.id = V4L2_CID_AUTO_EXPOSURE_BIAS;
    if (ioctl(fd, VIDIOC_QUERYCTRL, &query) < 0 || query.minimum != 0 ||
        query.maximum != 16 || query.default_value != 8) {
      close(fd);
      return;
    }
    ground_ae_running = true;
    ground_ae_thread = std::thread([this, fd]() {
      openhd::ground_ae::Controller controller;
      bool was_flying = false;
      while (ground_ae_running) {
        v4l2_control scene{}, ae{}, bias{};
        scene.id = V4L2_CID_SCENE_MODE;
        ae.id = V4L2_CID_EXPOSURE_AUTO;
        bias.id = V4L2_CID_AUTO_EXPOSURE_BIAS;
        const bool valid = ioctl(fd, VIDIOC_G_CTRL, &scene) == 0 &&
            ioctl(fd, VIDIOC_G_CTRL, &ae) == 0 &&
            ioctl(fd, VIDIOC_G_CTRL, &bias) == 0;
        const bool flying = valid && scene.value == V4L2_SCENE_MODE_BACKLIGHT &&
                            ae.value == V4L2_EXPOSURE_AUTO;
        if (flying != was_flying) {
          controller.reset();
          ground_luma = -1;
          log->info("Fly ground metering {}", flying ? "enabled" : "disabled");
        }
        ground_ae_sampling = flying;
        if (valid) {
          const int desired = flying
              ? controller.update(ground_luma.exchange(-1), bias.value) : 8;
          if (desired != bias.value) {
            bias.value = desired;
            // A separate thread performs the ISP transaction. Capture and
            // encoding never wait for an exposure-register write.
            if (ioctl(fd, VIDIOC_S_CTRL, &bias) < 0 && errno != EBUSY)
              log->warn("Cannot apply Fly AE compensation: {}", std::strerror(errno));
          }
        }
        was_flying = flying;
        for (int i=0; i<8 && ground_ae_running; ++i)
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      ground_ae_sampling = false;
      v4l2_control bias{};
      bias.id = V4L2_CID_AUTO_EXPOSURE_BIAS;
      bias.value = 8;
      ioctl(fd, VIDIOC_S_CTRL, &bias);
      close(fd);
    });
  }

  void stop_ground_ae() {
    ground_ae_running = false;
    ground_ae_sampling = false;
    if (ground_ae_thread.joinable()) ground_ae_thread.join();
  }

  std::optional<double> frame_start_age(const v4l2_buffer& buffer,
                                        const timespec& dequeued) {
    if (frame_sync_fd < 0) return std::nullopt;
    for (size_t i = 0; i < frame_starts.size(); ++i) {
      v4l2_event event{};
      if (retry_ioctl(frame_sync_fd, VIDIOC_DQEVENT, &event) < 0) break;
      if (event.type != V4L2_EVENT_FRAME_SYNC) continue;
      const auto sequence = event.u.frame_sync.frame_sequence;
      frame_starts[sequence % frame_starts.size()] =
          FrameStart{sequence, event.timestamp};
    }
    const auto& start = frame_starts[buffer.sequence % frame_starts.size()];
    if (!start || start->sequence != buffer.sequence) return std::nullopt;
    const auto& stamp = start->timestamp;
    const auto before_eof_ms = (buffer.timestamp.tv_sec - stamp.tv_sec) * 1000.0 +
                              buffer.timestamp.tv_usec / 1000.0 - stamp.tv_nsec / 1e6;
    if (before_eof_ms <= 0 || before_eof_ms >= 1000) return std::nullopt;
    return (dequeued.tv_sec - stamp.tv_sec) * 1000.0 +
           (dequeued.tv_nsec - stamp.tv_nsec) / 1e6;
  }

  bool capture_one_frame() {
    pollfd descriptor{capture_fd, POLLIN, 0};
    const int poll_result = poll(&descriptor, 1, 100);
    if (poll_result <= 0) return poll_result == 0 || errno == EINTR;
    v4l2_buffer buffer{};
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.m.planes = planes;
    buffer.length = capture_num_planes;
    if (retry_ioctl(capture_fd, VIDIOC_DQBUF, &buffer) < 0) {
      return errno == EAGAIN;
    }
    const auto captured = Clock::now();
    ++capture_frames;
    sequence_gaps += capture_sequence.observe(buffer.sequence);
    std::optional<double> age_ms;
    std::optional<double> frame_start_age_ms;
    const uint32_t timestamp_type = buffer.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK;
    const uint32_t timestamp_source =
        buffer.flags & V4L2_BUF_FLAG_TSTAMP_SRC_MASK;
    if (!timestamp_flags ||
        *timestamp_flags != (timestamp_type | timestamp_source)) {
      timestamp_flags = timestamp_type | timestamp_source;
      log->info(
          "V4L2 capture timestamp: clock {}, source {} (buffer age, not "
          "glass-to-glass latency)",
          timestamp_type == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC ? "monotonic"
                                                              : "unknown/copy",
          timestamp_source == V4L2_BUF_FLAG_TSTAMP_SRC_SOE ? "start of exposure"
                                                           : "end of frame");
    }
    if (timestamp_type == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC &&
        (buffer.timestamp.tv_sec || buffer.timestamp.tv_usec)) {
      timespec now{};
      if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        const double age = (now.tv_sec - buffer.timestamp.tv_sec) * 1000.0 +
                           now.tv_nsec / 1e6 -
                           buffer.timestamp.tv_usec / 1000.0;
        if (age >= 0) {
          age_ms = age;
          capture_age_latency.add(age);
          if (timestamp_source == V4L2_BUF_FLAG_TSTAMP_SRC_EOF)
            frame_start_age_ms = frame_start_age(buffer, now);
        }
      }
    }
    bool transferred = false;
    if (buffer.index < capture_buffers.size()) {
      const auto& mapped = capture_buffers[buffer.index];
      const size_t bytes = std::min<size_t>(planes[0].bytesused, mapped.size);
      const size_t offset = planes[0].data_offset;
      if (!(buffer.flags & V4L2_BUF_FLAG_ERROR) && offset <= bytes) {
        sample_ground(mapped, offset, bytes - offset);
        const auto* source = static_cast<const uint8_t*>(mapped.data) + offset;
        const openhd::mpp::Nv12Layout layout{
            capture_stride, capture_uv_offset};
        const int model = detection_model.load();
        if (detection_supported && model >= 0) {
          const int applied = applied_orientation.load();
          // Quarter turns need the encoder's width and height swapped.
          if ((applied & 4) == 0 && applied == orientation.load()) {
            const int profile = model & 3;
            const auto crop = layout.centered_crop(
                bytes - offset, capture_width, capture_height, width, height);
            if (crop) {
              const auto [y, uv] = *crop;
              if (!detection_tap || detection_tap->model() != profile)
                detection_tap.emplace(width, height, profile);
              detection_tap->sample(source + y, bytes - offset - y,
                                    {layout.stride, uv - y}, captured,
                                    static_cast<uint8_t>(applied), model >> 2);
            }
          }
        } else if (detection_tap) {
          detection_tap.reset();
        }
        // Recording receives capture before any TX rate-control, encode or
        // output callback work. Each encoder has a separate input queue.
        enqueue_recording(source, bytes - offset, layout, captured);
        transferred = enqueue_transmission(source, bytes - offset, layout,
            offset == 0 ? mapped.imported : nullptr, buffer.index,
            captured, age_ms, frame_start_age_ms);
      } else {
        ++invalid_capture_frames;
      }
    } else {
      log->error("V4L2 returned an invalid capture buffer index");
      return false;
    }
    if (transferred) return true;
    if (retry_ioctl(capture_fd, VIDIOC_QBUF, &buffer) < 0) {
      log->error("Cannot requeue V4L2 buffer: {}", std::strerror(errno));
      return false;
    }
    return true;
  }

  void run() {
    while (running &&
           !owner.m_camera_holder->get_settings().enable_streaming) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!running) return;
    X21EncoderPower encoder_power;
    if (OHDPlatform::instance().is_x21() &&
        owner.m_camera_holder->get_camera().camera_type ==
            X_CAM_TYPE_X21_ARDUCAM_PIVARIETY) {
      if (!encoder_power.acquire()) {
        log->error("Cannot keep X21 encoder powered for Pivariety capture");
        running = false;
        return;
      }
      log->info("X21 encoder runtime suspend disabled during Pivariety capture");
    }
    openhd::LinkActionHandler::instance().set_cam_info_status(
        owner.m_camera_holder->get_camera().index,
        CameraStream::CAM_STATUS_RESTARTING);
    current_capture_time = Clock::now();
    auto active_format = owner.m_camera_holder->output_format();
    const auto& input = owner.m_camera_holder->get_settings().streamed_video_format;
    const bool capture_at_output_size =
        owner.m_camera_holder->uses_hdmi_isp_scale() ||
        owner.m_camera_holder->get_camera().requires_rockchip1126_mpp_testsrc_pipeline();
    capture_width = capture_at_output_size ? active_format.width : input.width;
    capture_height = capture_at_output_size ? active_format.height : input.height;
    if (!init_mpp(active_format) || !setup_capture() || !init_transmit_worker()) {
      cleanup();
      running = false;
      return;
    }
    publish_encoder_format(active_format);
    load_codec_header(true);
    detection_supported = OHDPlatform::instance().is_zero3w() &&
                          owner.m_camera_holder->get_camera().index == 0 &&
                          openhd::detection::available();
    init_record_worker();
    start_ground_ae();
    const auto imported_count =
        std::count_if(capture_buffers.begin(), capture_buffers.end(),
                      [](const auto& b) { return b.imported != nullptr; });
    log->info(
        "MPP capture input: {}/{} DMA buffers imported, copy fallback "
        "available, force-copy {}",
        imported_count, capture_buffers.size(), force_copy ? "on" : "off");
    log->info("video-backend cam={} backend=native-mpp encoder=rockchip-mpp "
              "gstreamer=false tx_encoder_initialized=true dual_encoder_capable=true "
              "record_mode={} record_target_kbit_s={}",
              owner.m_camera_holder->get_camera().index, record_mode.load(),
              std::max(5000, record_bitrate_kbits.load()));
    log->info("Native MPP encoder active: {}x{}, center ROI {}",
              width, height, roi_cfg.number ? "on" : "off");
    const int fps = std::max(
        1, configured_fps);
    const auto frame_period = std::chrono::microseconds(1000000 / fps);
    auto next_frame = std::chrono::steady_clock::now();
    uint64_t synthetic_index = 0;
    while (running) {
      const int requested_scale = pending_scale.exchange(-1);
      if (requested_scale >= 0) {
        const auto requested = scaled_video_format(input, requested_scale);
        if (!(requested == active_format) && !resize_output(requested, active_format))
          break;
      }
      if (synthetic_capture) {
        const auto captured = Clock::now();
        fill_synthetic_frame(synthetic_index++);
        const openhd::mpp::Nv12Layout layout{width, width * height};
        enqueue_recording(synthetic_frame.data(), synthetic_frame.size(),
                          layout, captured);
        enqueue_transmission(synthetic_frame.data(), synthetic_frame.size(),
                             layout, nullptr, {}, captured, {});
        next_frame += frame_period;
        std::this_thread::sleep_until(next_frame);
      } else if (!capture_one_frame()) {
        break;
      }
      const auto now = std::chrono::steady_clock::now();
      report_latency(now);
    }
    cleanup();
    running = false;
  }

  bool resize_output(const VideoFormat& requested, VideoFormat& active) {
    // Capture and ISP keep running. Retire encoder jobs before changing the
    // input layout shared by TX, recording and detection.
    release_encoders();
    if (init_mpp(requested) && init_transmit_worker()) {
      active = requested;
      log->info("Changed Zero 3W output to {}x{} at {} fps with capture running",
                width, height, configured_fps);
    } else {
      release_encoders();
      log->error("Cannot switch to {}x{}; restoring {}x{}",
                 requested.width, requested.height, active.width, active.height);
      if (!init_mpp(active) || !init_transmit_worker()) return false;
    }
    detection_tap.reset();
    load_codec_header(false);
    // Send the new headers alongside the first IDR from the resized encoder.
    force_keyframe_pending = true;
    init_record_worker();
    publish_encoder_format(active);
    return true;
  }

  bool dma_layout_compatible_for_native_output() const {
    if (!capture_stride || capture_width != width || capture_height != height ||
        capture_stride != hor_stride || capture_uv_offset % capture_stride != 0)
      return false;
    const auto luma_rows = capture_uv_offset / capture_stride;
    return luma_rows >= height && luma_rows <= align16(height);
  }

  bool dma_layout_compatible() const {
    return !force_copy && capture_width == width && capture_height == height &&
           capture_num_planes == 1 &&
           openhd::mpp::Nv12Layout{capture_stride, capture_uv_offset}.matches(
               hor_stride, ver_stride);
  }

  bool copy_nv12(const uint8_t* source, size_t source_size,
                 openhd::mpp::Nv12Layout layout, MppBuffer target) {
    const auto crop = layout.centered_crop(
        source_size, capture_width, capture_height, width, height);
    if (!source || !crop) return false;
    const auto [y, uv] = *crop;
    const auto* source_y = source + y;
    const auto* source_uv = source + uv;
#if !defined(OPENHD_LEGACY_MPP_API)
    if (mpp_buffer_sync_begin(target) != MPP_OK) return false;
#endif
    auto* destination = static_cast<uint8_t*>(mpp_buffer_get_ptr(target));
    if (destination) {
      std::memset(destination, 0, hor_stride * ver_stride * 3 / 2);
      for (RK_U32 row = 0; row < height; ++row)
        std::memcpy(destination + row * hor_stride,
                    source_y + static_cast<size_t>(row) * layout.stride, width);
      for (RK_U32 row = 0; row < height / 2; ++row)
        std::memcpy(destination + hor_stride * ver_stride + row * hor_stride,
                    source_uv + static_cast<size_t>(row) * layout.stride, width);
    }
#if !defined(OPENHD_LEGACY_MPP_API)
    if (mpp_buffer_sync_end(target) != MPP_OK) return false;
#endif
    return destination != nullptr;
  }

  void requeue_capture(unsigned index) {
    v4l2_buffer buffer{};
    v4l2_plane planes[VIDEO_MAX_PLANES]{};
    buffer.index = index;
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.m.planes = planes;
    buffer.length = capture_num_planes;
    if (retry_ioctl(capture_fd, VIDIOC_QBUF, &buffer) < 0) {
      log->error("Cannot return TX capture buffer: {}", std::strerror(errno));
      running = false;
    }
  }

  // True means the capture lease owns QBUF, including queue rejection.
  bool enqueue_transmission(const uint8_t* source, size_t bytes,
      openhd::mpp::Nv12Layout layout, MppBuffer imported,
      std::optional<unsigned> capture_index, Clock::time_point captured,
      std::optional<double> age_ms,
      std::optional<double> frame_start_age_ms = std::nullopt) {
    const auto slot = transmit_queue.reserve();
    if (!slot) { ++transmit_drops; return false; }
    TransmitJob job;
    job.captured = captured;
    job.age_ms = age_ms;
    job.frame_start_age_ms = frame_start_age_ms;
    const bool retain = capture_index && imported && dma_layout_compatible() &&
                        debug_noise_percent.load() == 0;
    if (retain) {
      job.input = imported;
      job.capture_bytes = bytes;
      job.capture = std::shared_ptr<const uint8_t>(source,
          [this, index = *capture_index](const uint8_t*) { requeue_capture(index); });
    } else {
      const auto begin = Clock::now();
      if (!copy_nv12(source, bytes, layout, transmit_inputs[*slot])) {
        transmit_queue.release(*slot);
        ++transmit_drops;
        return false;
      }
      copy_latency.add(elapsed_ms(begin));
      job.input = transmit_inputs[*slot];
      job.copied = true;
    }
    if (!transmit_queue.publish(*slot, std::move(job))) ++transmit_drops;
    return retain;
  }

  bool init_transmit_worker() {
    transmit_queue.reset();
    for (auto& input : transmit_inputs) {
      if (mpp_buffer_get(group, &input, hor_stride * ver_stride * 3 / 2)) {
        log->error("Cannot allocate TX input pool");
        return false;
      }
    }
    transmit_worker_running = true;
    transmit_thread = std::thread([this]() {
      while (transmit_worker_running) {
        auto queued = transmit_queue.wait(std::chrono::milliseconds(100));
        if (!queued) continue;
        const bool ok = encode_transmission(queued->second);
        if (!ok) {
          // Failed MPP input may still be owned by hardware. Retire that
          // context before releasing the job's capture lease.
          if (ctx) mpp_destroy(ctx);
          slice_input.retired();
          ctx = nullptr;
          mpi = nullptr;
          running = false;
        }
        queued->second.capture.reset();
        transmit_queue.release(queued->first);
        if (!ok) break;
      }
    });
    return true;
  }

  void stop_transmit_worker() {
    transmit_worker_running = false;
    transmit_queue.stop();
    if (transmit_thread.joinable()) transmit_thread.join();
    for (auto& input : transmit_inputs) {
      if (input) mpp_buffer_put(input);
      input = nullptr;
    }
  }

  bool encode_transmission(const TransmitJob& job) {
    current_capture_time = job.captured;
    current_capture_age_ms = job.age_ms;
    current_frame_start_age_ms = job.frame_start_age_ms;
    update_bitrate_sweep();
    const int requested_orientation = orientation.load();
    if (requested_orientation != applied_orientation) {
      if (configure_orientation(cfg, requested_orientation) &&
          !mpi->control(ctx, MPP_ENC_SET_CFG, cfg)) {
        applied_orientation = requested_orientation;
        force_keyframe_pending = true;
        log->info("Live MPP orientation: rotation={} flip={}",
                  (requested_orientation >> 2) * 90, requested_orientation & 3);
      } else {
        log->warn("MPP rejected a live orientation update");
        orientation = applied_orientation.load();
      }
    }
    // The DMA lease remains valid until encode_transmission returns.
    std::optional<int> luma;
    if (job.capture && zero3w_avc && width == 1920 && height == 1080 &&
        configured_fps == 60 && bitrate_kbits.load() == 12000) {
      luma = openhd::mpp::live_luma(job.capture.get(), job.capture_bytes,
                                    hor_stride, width, height);
    }
    const bool limit = exposure_step.observe(luma);
    const bool changed = limit != exposure_limit;
    exposure_limit = limit;
    const bool update_rate = rate_dirty.exchange(false);
    if (update_rate || (changed && !startup_frames)) {
      if (update_rate)
        apply_rate_control();
      else
        set_live_p_min(qp_min.load(), qp_max.load());
      if (mpi->control(ctx, MPP_ENC_SET_CFG, cfg)) {
        log->warn("MPP rejected a dynamic bitrate/QP update");
        rate_dirty = true;
      }
    }
    if (job.copied) {
      if (debug_noise_percent.load() > 0) {
#if !defined(OPENHD_LEGACY_MPP_API)
        if (mpp_buffer_sync_begin(job.input) != MPP_OK) return false;
#endif
        add_noise(static_cast<uint8_t*>(mpp_buffer_get_ptr(job.input)));
#if !defined(OPENHD_LEGACY_MPP_API)
        if (mpp_buffer_sync_end(job.input) != MPP_OK) return false;
#endif
      }
      ++copied_frames;
    } else ++dma_frames;
    const bool success = encode_context(ctx, mpi, job.input, true);
    // Restore the latest user limits before submitting the next picture.
    if (success && startup_frames > 0 && --startup_frames == 0)
      rate_dirty = true;
    return success;
  }

  bool encode_context(MppCtx encoder_ctx, MppApi* encoder_mpi,
                      MppBuffer encoder_input, bool transmit) {
    const auto encode_begin = Clock::now();
    MppFrame frame = nullptr;
    if (mpp_frame_init(&frame) != MPP_OK) {
      return false;
    }
    mpp_frame_set_width(frame, width);
    mpp_frame_set_height(frame, height);
    mpp_frame_set_hor_stride(frame, hor_stride);
    mpp_frame_set_ver_stride(frame, ver_stride);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_buffer(frame, encoder_input);
    if (transmit && roi_cfg.number) {
      mpp_meta_set_ptr(mpp_frame_get_meta(frame), KEY_ROI_DATA, &roi_cfg);
    }
    const bool request_keyframe =
        transmit && recovery.due(force_keyframe_pending.exchange(false));
    const bool transmit_parts = transmit && subframe_enabled;
    if (transmit) pending_handoff_timestamp = {};
    const auto capture_us = std::chrono::duration_cast<std::chrono::microseconds>(
        current_capture_time.time_since_epoch()).count();
    const uint32_t slice_timestamp = static_cast<uint32_t>(
        static_cast<uint64_t>(capture_us) * 9 / 100);
    const auto send_codec_header = [&]() {
      const auto length = static_cast<int>(codec_header.size());
      if (transmit_parts)
        return rtp->feed_access_unit_part(codec_header.data(), length, slice_timestamp, false);
      rtp->feed_multiple_nalu(codec_header.data(), length);
      return true;
    };
    bool header_sent_for_frame = false;
    if (request_keyframe && !codec_header.empty()) {
      if (!send_codec_header()) {
        mpp_frame_deinit(&frame);
        return false;
      }
      header_sent_for_frame = true;
    }
    if (request_keyframe &&
        encoder_mpi->control(encoder_ctx, MPP_ENC_SET_IDR_FRAME, nullptr)) {
      log->warn("MPP rejected the force-keyframe request");
    }
    MppPacket output = nullptr;
    if (transmit && tx_packet_buffer) {
      if (mpp_packet_init_with_buffer(&output, tx_packet_buffer)) {
        mpp_frame_deinit(&frame);
        return false;
      }
      mpp_packet_set_length(output, 0);
    }
    if (transmit_parts) {
      if (!slice_input.submit(encoder_mpi, encoder_ctx, frame, output)) {
        if (output) mpp_packet_deinit(&output);
        mpp_frame_deinit(&frame);
        log->error("MPP failed to enqueue the live input task");
        return false;
      }
    } else {
      if (output)
        mpp_meta_set_packet(mpp_frame_get_meta(frame), KEY_OUTPUT_PACKET, output);
      if (encoder_mpi->encode_put_frame(encoder_ctx, frame)) {
        log->warn("MPP {} channel failed to accept an input frame",
                  transmit ? "transmit" : "recording");
        mpp_frame_deinit(&frame);
        return false;
      }
      mpp_frame_deinit(&frame);
    }
    RK_U32 end_of_image = 0;
    size_t transmit_frame_bytes = 0;
    bool frame_is_keyframe = false;
    unsigned partitions = 0;
    std::optional<Clock::time_point> first_encoded_output;
    std::optional<Clock::time_point> first_slice_available;
    const auto output_deadline = Clock::now() + std::chrono::seconds(2);
    do {
      MppPacket packet = nullptr;
      if (encoder_mpi->encode_get_packet(encoder_ctx, &packet) || !packet) {
        if (packet) mpp_packet_deinit(&packet);
        log->error(
            "MPP {} output failed; input remains owned until encoder "
            "destruction",
            transmit ? "transmit" : "recording");
        return false;
      }
      const auto* data =
          static_cast<const uint8_t*>(mpp_packet_get_pos(packet));
      const size_t length = mpp_packet_get_length(packet);
      const bool is_partition = mpp_packet_is_partition(packet);
      end_of_image = !is_partition || mpp_packet_is_eoi(packet);
      using openhd::mpp::SlicePacket;
      auto delivery = SlicePacket::Whole;
      if (transmit_parts) {
        delivery = openhd::mpp::slice_packet(
            partitions == 0, is_partition, mpp_packet_is_soi(packet),
            end_of_image, length != 0);
        if (delivery == SlicePacket::Invalid || (length && !data)) {
          mpp_packet_deinit(&packet);
          rtp->abort_access_unit();
          log->error("Invalid MPP slice sequence at packet {}", partitions);
          return false;
        }
        ++partitions;
        const auto available = Clock::now();
        if (delivery == SlicePacket::More && !first_slice_available)
          first_slice_available = available;
        if (delivery == SlicePacket::Last && first_slice_available) {
          first_slice_latency.add(std::chrono::duration<double, std::milli>(
                                      *first_slice_available - encode_begin).count());
          slice_output_span.add(std::chrono::duration<double, std::milli>(
                                   available - *first_slice_available).count());
        }
      }
      size_t second_slice = 0;
      if (data && length) {
        if (transmit) {
          if (!first_encoded_output) {
            first_encoded_output = Clock::now();
            pending_handoff_timestamp = *first_encoded_output;
          }
          if (is_x21 || zero3w_avc) {
            // Scan cached bytes. Walking the MPP DMA mapping byte by byte
            // costs several ms per AVC picture on the Zero 3W. Copy each
            // available partition immediately, including early slices.
            tx_bitstream.assign(data, data + length);
            data = tx_bitstream.data();
          }
          RK_S32 is_intra = 0;
          MppMeta meta = mpp_packet_get_meta(packet);
          if (meta)
            mpp_meta_get_s32(meta, KEY_OUTPUT_INTRA, &is_intra);
          const bool buffered_avc = transmit_parts && zero3w_avc &&
                                    delivery == SlicePacket::Whole;
          const auto slices = buffered_avc ? openhd::mpp::avc_slices(data, length)
                                           : openhd::mpp::AvcSlices{};
          second_slice = slices.second;
          const bool is_keyframe = is_intra ||
              (buffered_avc ? slices.idr : is_keyframe_au(data, length));
          frame_is_keyframe = frame_is_keyframe || is_keyframe;
          if (is_keyframe && !header_sent_for_frame && !codec_header.empty()) {
            if (!send_codec_header()) {
              mpp_packet_deinit(&packet);
              return false;
            }
            header_sent_for_frame = true;
          }
          if (is_keyframe)
            transmitting_keyframe = true;
          transmit_frame_bytes += length;
          perf_window_bytes += length;
          if (!transmit_parts)
            rtp->feed_multiple_nalu(data, static_cast<int>(length),
                                    intra_refresh_enabled);
        } else {
          record_au.insert(record_au.end(), data, data + length);
        }
      }
      if (transmit_parts) {
        // A whole packet is already at EOI. Hand its first slice to the
        // transport before packetizing the remainder, without waiting for
        // another MPP packet. Native partitions go straight through.
        if (partitions == 1 && last_slice_delivery != delivery) {
          log->info("MPP slice delivery: {}",
                    delivery == SlicePacket::More ? "partition before EOI" :
                    second_slice ? "whole at EOI, split RTP" : "whole at EOI");
          last_slice_delivery = delivery;
        }
        auto emit = [&](const uint8_t* bytes, size_t count, bool last) {
          return rtp->feed_access_unit_part(bytes, static_cast<int>(count),
                                            slice_timestamp, last,
                                            intra_refresh_enabled);
        };
        if ((second_slice && !emit(data, second_slice, false)) ||
            !emit(second_slice ? data + second_slice : data,
                  length - second_slice, end_of_image)) {
          mpp_packet_deinit(&packet);
          rtp->abort_access_unit();
          log->error("Cannot packetize MPP slice at packet {}", partitions - 1);
          return false;
        }
      }
      mpp_packet_deinit(&packet);
      if (transmit && end_of_image) transmitting_keyframe = false;
      if (!end_of_image && Clock::now() >= output_deadline) {
        log->error("MPP partition output exceeded deadline");
        return false;
      }
    } while (!end_of_image);
    if (transmit_parts && !slice_input.reclaim(encoder_mpi, encoder_ctx)) {
      log->error("MPP did not return the live input after EOI");
      return false;
    }
    if (!transmit && !record_au.empty()) {
      const bool record_keyframe = is_keyframe_au(record_au.data(), record_au.size());
      AsyncMatroskaRecorder::Packet output{
          std::move(record_au),
          record_keyframe ? record_header : std::vector<uint8_t>{},
          record_timestamp_ms, record_keyframe, record_capture_time};
      if (!record_muxer.enqueue(std::move(output))) {
        log->error("MPP recording writer failed or its byte budget is full: {}",
                   record_muxer.error());
        return false;
      }
    }
    if (transmit) {
      encode_latency.add(elapsed_ms(encode_begin));
      dequeue_to_output_latency.add(elapsed_ms(current_capture_time));
      if (current_capture_age_ms)
        capture_to_output_latency.add(*current_capture_age_ms +
                                      elapsed_ms(current_capture_time));
    } else {
      recording_encode_latency.add(elapsed_ms(encode_begin));
    }
    if (transmit) {
      // Pace filler against wall-clock time, not configured FPS. The hardware
      // may output fewer frames than requested; per-frame padding would then
      // undershoot the requested link bitrate by that same ratio.
      const auto now = std::chrono::steady_clock::now();
      const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  now - perf_window_start)
                                  .count();
      const size_t target_window_bytes =
          static_cast<size_t>(std::max(1000, bitrate_kbits.load())) * 1000ULL *
          static_cast<size_t>(std::max<int64_t>(0, elapsed_ms)) / 8ULL / 1000ULL;
      if (synthetic_capture && !transmit_parts && perf_window_bytes < target_window_bytes) {
        const auto padding = emit_bitrate_padding(target_window_bytes -
                                                  perf_window_bytes);
        transmit_frame_bytes += padding;
        perf_window_bytes += padding;
      }
      diagnostic_tx_bytes += transmit_frame_bytes;
      ++diagnostic_tx_frames;
      if (frame_is_keyframe) ++diagnostic_tx_keyframes;
      if (first_encoded_output) {
        perf_encode_us += std::chrono::duration_cast<std::chrono::microseconds>(
                              *first_encoded_output - current_capture_time).count();
        ++perf_encode_samples;
        if (current_frame_start_age_ms) {
          perf_frame_start_us += static_cast<int64_t>(*current_frame_start_age_ms * 1000);
          ++perf_frame_start_samples;
        }
        if (!synthetic_capture && current_capture_age_ms) {
          perf_capture_us += static_cast<int64_t>(*current_capture_age_ms * 1000);
          ++perf_capture_samples;
        }
      }
      ++perf_window_frames;
      const auto elapsed = now - perf_window_start;
      if (elapsed >= std::chrono::seconds(1)) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    elapsed)
                                    .count();
        const auto bitrate_bps = static_cast<uint32_t>(
            perf_window_bytes * 8ULL * 1000ULL /
            static_cast<uint64_t>(std::max<int64_t>(1, elapsed_ms)));
        const auto fps = static_cast<uint16_t>(
            perf_window_frames * 1000ULL /
            static_cast<uint64_t>(std::max<int64_t>(1, elapsed_ms)));
        openhd::LinkActionHandler::CamLatency latency;
        if (perf_encode_samples > 0) {
          if (perf_capture_samples > 0)
            latency.capture_us = perf_capture_us / perf_capture_samples;
          if (perf_frame_start_samples > 0)
            latency.frame_start_capture_us = perf_frame_start_us / perf_frame_start_samples;
          latency.encode_us = perf_encode_us / perf_encode_samples;
          latency.sample_time_us =
              std::chrono::duration_cast<std::chrono::microseconds>(
                  now.time_since_epoch()).count();
        }
        openhd::LinkActionHandler::instance().set_cam_info_perf(
            owner.m_camera_holder->get_camera().index, bitrate_bps, fps, latency);
        perf_capture_us = perf_encode_us = 0;
        perf_capture_samples = perf_encode_samples = 0;
        perf_frame_start_us = 0;
        perf_frame_start_samples = 0;
        perf_window_bytes = 0;
        perf_window_frames = 0;
        perf_window_start = now;
      }
    }
    return true;
  }

  void init_record_worker() {
    record_queue.reset();
    recording_enabled = false;
    record_worker_available = true;
    for (auto& buffer : record_inputs) {
      if (mpp_buffer_get(group, &buffer, hor_stride * ver_stride * 3 / 2) !=
          MPP_OK) {
        log->warn(
            "Cannot allocate recording input pool; transmission remains "
            "available");
        record_worker_available = false;
        for (auto& allocated : record_inputs) {
          if (allocated) mpp_buffer_put(allocated);
          allocated = nullptr;
        }
        return;
      }
    }
    record_worker_running = true;
    record_thread = std::thread([this] { recording_loop(); });
  }

  void enqueue_recording(const uint8_t* source, size_t bytes,
                         openhd::mpp::Nv12Layout layout,
                         Clock::time_point captured) {
    record_mode = owner.m_camera_holder->get_settings().air_recording;
    const bool enabled = recording_requested() && record_worker_available;
    if (recording_enabled.exchange(enabled) != enabled) {
      ++record_epoch;
      record_queue.discard_pending();
    }
    if (!enabled) return;
    const auto slot = record_queue.reserve();
    if (!slot) {
      ++recording_drops;
      return;  // Drop raw input only; never discard encoded reference frames.
    }
    const auto begin = Clock::now();
    if (!copy_nv12(source, bytes, layout, record_inputs[*slot])) {
      record_queue.release(*slot);
      ++recording_drops;
      return;
    }
    recording_copy_latency.add(elapsed_ms(begin));
    record_queue.publish(*slot, RecordJob{captured, Clock::now(),
                                          record_epoch.load()});
  }

  void recording_loop() {
    uint64_t active_epoch = 0;
    auto last_space_check = Clock::now();
    auto retry_after = Clock::time_point{};
    while (record_worker_running) {
      auto queued = record_queue.wait(std::chrono::milliseconds(100));
      if (!record_worker_running) break;
      if (!recording_enabled || !recording_requested()) {
        if (queued) record_queue.release(queued->first);
        record_queue.discard_pending();
        stop_recording();
        continue;
      }
      if (!queued) continue;
      const auto slot = queued->first;
      const auto& job = queued->second;
      if (job.epoch != record_epoch.load()) {
        record_queue.release(slot);
        continue;
      }
      if (active_epoch != job.epoch) {
        stop_recording();
        active_epoch = job.epoch;
        retry_after = Clock::time_point{};
      }
      recording_queue_latency.add(elapsed_ms(job.queued));
      bool ok = false;
      const auto begin = Clock::now();
      if (begin < retry_after) {
        record_queue.release(slot);
        ++recording_drops;
        continue;
      }
      if (start_recording()) {
        record_capture_time = job.captured;
        if (!record_time_origin) record_time_origin = job.captured;
        record_timestamp_ms = static_cast<uint64_t>(std::max<int64_t>(
            0, std::chrono::duration_cast<std::chrono::milliseconds>(
                   job.captured - *record_time_origin)
                   .count()));
        if (record_rate_dirty.exchange(false)) {
          apply_record_rate_control();
          if (record_mpi->control(record_ctx, MPP_ENC_SET_CFG, record_cfg))
            log->warn("MPP rejected a dynamic recording-quality update");
        }
        const int requested_orientation = orientation.load();
        if (requested_orientation != recorded_orientation &&
            configure_orientation(record_cfg, requested_orientation) &&
            !record_mpi->control(record_ctx, MPP_ENC_SET_CFG, record_cfg)) {
          recorded_orientation = requested_orientation;
          record_mpi->control(record_ctx, MPP_ENC_SET_IDR_FRAME, nullptr);
        }
        ok = encode_context(record_ctx, record_mpi, record_inputs[slot], false);
      }
      if (!ok) {
        // Destroy before recycling the input slot: a timed-out encoder may
        // still be reading it. Clear partial output and restart with fresh
        // headers.
        stop_recording();
        ++recording_drops;
        retry_after = Clock::now() + std::chrono::seconds(1);
      }
      record_queue.release(slot);
      if (Clock::now() - last_space_check >= std::chrono::seconds(5)) {
        last_space_check = Clock::now();
        owner.m_camera_holder->check_remaining_space_air_recording(false);
        record_mode = owner.m_camera_holder->get_settings().air_recording;
      }
    }
    stop_recording();
  }

  void stop_record_worker() {
    recording_enabled = false;
    record_worker_running = false;
    record_queue.stop();
    if (record_thread.joinable()) record_thread.join();
    for (auto& buffer : record_inputs) {
      if (buffer) mpp_buffer_put(buffer);
      buffer = nullptr;
    }
    record_worker_available = false;
  }

  void report_latency(Clock::time_point now) {
    if (now - last_latency_report < std::chrono::seconds(5)) return;
    const double seconds = std::chrono::duration<double>(now - last_latency_report).count();
    last_latency_report = now;
    const auto tx_bytes = diagnostic_tx_bytes.exchange(0);
    const auto tx_frames = diagnostic_tx_frames.exchange(0);
    const auto captured_frames = capture_frames;
    capture_frames = 0;
    const auto rec_bytes = diagnostic_record_bytes.exchange(0);
    const auto rec_frames = diagnostic_record_frames.exchange(0);
    const auto tx_keyframes = diagnostic_tx_keyframes.exchange(0);
    const auto rec_keyframes = diagnostic_record_keyframes.exchange(0);
    const bool initialized = recording_encoder_initialized.load();
    const bool output = recording_has_output.load();
    const auto& settings = owner.m_camera_holder->get_settings();
    const auto drops = recording_drops.load();
    const auto state = fmt::format(
        "{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}:{}",
        record_mode.load(), armed.load(), recording_requested(), record_worker_available,
        initialized, output, tx_frames > 0, rec_frames > 0,
        requested_bitrate_kbits.load(), bitrate_kbits.load(), record_bitrate_kbits.load(),
        qp_min.load(), qp_max.load(), record_qp_min.load(), record_qp_max.load(),
        live_gop, drops != diagnostic_previous_drops,
        sequence_gaps != diagnostic_previous_gaps, invalid_capture_frames != diagnostic_previous_invalid);
    diagnostic_previous_drops = drops;
    diagnostic_previous_gaps = sequence_gaps;
    diagnostic_previous_invalid = invalid_capture_frames;
    const bool changed = state != last_diagnostic_state;
    last_diagnostic_state = state;
    if (changed) log->info(
        "video-diag cam={} backend=native-mpp encoder=rockchip-mpp "
        "gstreamer=false format={}x{}@{} codec={} window_s={:.2f} "
        "record_mode={} armed={} record_requested={} record_worker_available={} "
        "record_encoder_initialized={} record_has_output={} dual_encoder_active={} "
        "tx_requested_kbit_s={} tx_target_kbit_s={} tx_measured_kbit_s={:.1f} "
        "capture_fps={:.1f} tx_fps={:.1f} tx_frames={} tx_keyframes={} tx_gop_frames={} "
        "record_target_kbit_s={} record_measured_kbit_s={:.1f} record_fps={:.1f} "
        "record_frames={} record_keyframes={} record_gop_frames={} "
        "tx_qp_min={} tx_qp_max={} record_qp_min={} record_qp_max={} "
        "record_raw_drops_total={} rate_scope=elementary-video-before-RTP-and-mux",
        owner.m_camera_holder->get_camera().index, width, height, configured_fps,
        coding == MPP_VIDEO_CodingHEVC ? "h265" : "h264", seconds,
        record_mode.load(), armed.load(), recording_requested(), record_worker_available,
        initialized, output, initialized && output && tx_frames > 0 && rec_frames > 0,
        requested_bitrate_kbits.load(), std::max(1000, bitrate_kbits.load()),
        tx_bytes * 8.0 / seconds / 1000.0,
        synthetic_capture ? 0.0 : captured_frames / seconds,
        tx_frames / seconds, tx_frames,
        tx_keyframes, live_gop,
        std::max(5000, record_bitrate_kbits.load()), rec_bytes * 8.0 / seconds / 1000.0,
        rec_frames / seconds, rec_frames, rec_keyframes,
        std::max(1, settings.streamed_video_format.framerate * 2),
        qp_min.load(), qp_max.load(), record_qp_min.load(), record_qp_max.load(),
        recording_drops.load());
    const auto report = [this, changed](const char* stage,
                               openhd::mpp::LatencySamples& samples) {
      const auto sorted = samples.take();
      if (changed && !sorted.empty())
        log->info(
            "MPP latency {} ms: p50 {:.3f}, p95 {:.3f}, max {:.3f}, samples {}",
            stage, openhd::mpp::LatencySamples::percentile(sorted, 50),
            openhd::mpp::LatencySamples::percentile(sorted, 95), sorted.back(),
            sorted.size());
    };
    report("capture-buffer-age", capture_age_latency);
    report("transmit-copy", copy_latency);
    report("transmit-encode-and-output", encode_latency);
    report("output-callback", output_callback_latency);
    report("dequeue-to-output", dequeue_to_output_latency);
    report("capture-timestamp-to-output", capture_to_output_latency);
    if (subframe_enabled) {
      report("submit-path-to-first-slice", first_slice_latency);
      report("first-slice-to-eoi", slice_output_span);
    }
    report("recording-copy", recording_copy_latency);
    report("recording-queue", recording_queue_latency);
    report("recording-encode-and-enqueue", recording_encode_latency);
    report("recording-writer-queue", recording_writer_queue_latency);
    report("recording-write", recording_write_latency);
    report("recording-dequeue-to-write", recording_total_latency);
    if (changed) log->info(
        "MPP input totals: DMA {}, copy {}, capture sequence gaps {}, invalid "
        "frames {}, recording raw drops {}, transmit raw drops {}",
        dma_frames.load(), copied_frames.load(), sequence_gaps, invalid_capture_frames,
        recording_drops.load(), transmit_drops.load());
  }

  size_t emit_bitrate_padding(size_t bytes) {
    // H.264/H.265 filler NAL units are ignored by decoders but consume the
    // same RTP/link bandwidth as ordinary video. This makes a requested MPP
    // bitrate testable with low-complexity synthetic scenes without polluting
    // the high-quality recording stream.
    size_t emitted = 0;
    const bool h265 = coding == MPP_VIDEO_CodingHEVC;
    while (bytes >= (h265 ? 6U : 5U)) {
      const size_t payload = std::min<size_t>(bytes - (h265 ? 6U : 5U), 60000);
      std::vector<uint8_t> filler;
      filler.reserve(payload + (h265 ? 6U : 5U));
      filler.insert(filler.end(), {0, 0, 0, 1});
      if (h265)
        filler.insert(filler.end(), {static_cast<uint8_t>(38U << 1), 1});
      else
        filler.push_back(0x0c);  // H.264 filler_data NAL unit
      filler.insert(filler.end(), payload, 0);
      // rbsp_trailing_bits terminates the filler NAL cleanly.
      filler.back() = 0x80;
      rtp->feed_multiple_nalu(filler.data(), static_cast<int>(filler.size()));
      emitted += filler.size();
      if (filler.size() >= bytes) break;
      bytes -= filler.size();
    }
    return emitted;
  }

  void configure_center_roi() {
    // sqrt(0.5) on both axes covers half the frame. Round to MPP's block grid.
    constexpr double axis_scale = 0.7071067811865476;
    const auto align_to_block = [](double pixels) {
      return static_cast<int>((pixels + 8) / 16) * 16;
    };
    roi_region.w = align_to_block(width * axis_scale);
    roi_region.h = align_to_block(height * axis_scale);
    roi_region.x = align_to_block((width - roi_region.w) / 2.0);
    roi_region.y = align_to_block((height - roi_region.h) / 2.0);
    // Keep the QP relative to the frame QP chosen by CBR.
    roi_region.quality = -10;
    roi_region.area_map_en = 1;
    openhd::mpp::set_single_roi(roi_cfg, roi_region);
  }


  void update_recording_snapshot() {
    const auto& s = owner.m_camera_holder->get_settings();
    record_mode = s.air_recording;
    record_bitrate_kbits = s.mpp_record_bitrate_kbits;
    record_qp_min = s.mpp_record_qp_min;
    record_qp_max = s.mpp_record_qp_max;
    record_rate_dirty = true;
  }

  void update_debug_snapshot() {
    const auto& s = owner.m_camera_holder->get_settings();
    debug_noise_percent = s.mpp_debug_noise_percent;
    debug_packet_loss_percent = s.mpp_debug_packet_loss_percent;
    debug_keyframe_loss_percent = s.mpp_debug_keyframe_loss_percent;
    debug_bitrate_min_kbits = s.mpp_debug_bitrate_min_kbits;
    debug_bitrate_max_kbits = s.mpp_debug_bitrate_max_kbits;
    debug_bitrate_period_seconds = s.mpp_debug_bitrate_period_seconds;
    const bool was_sweeping = debug_bitrate_sweep.exchange(
        s.mpp_debug_bitrate_sweep);
    sweep_epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    if (!s.mpp_debug_bitrate_sweep) {
      bitrate_kbits = requested_bitrate_kbits.load();
      rate_dirty = true;
    } else if (!was_sweeping) {
      bitrate_kbits = debug_bitrate_min_kbits.load();
      rate_dirty = true;
    }
    log->info("MPP video test mode: noise {}%, RTP loss {}%, keyframe loss "
              "{}%, sweep {} "
              "({}-{} kbit/s over {}s)",
              debug_noise_percent.load(), debug_packet_loss_percent.load(),
              debug_keyframe_loss_percent.load(),
              debug_bitrate_sweep.load() ? "on" : "off",
              debug_bitrate_min_kbits.load(), debug_bitrate_max_kbits.load(),
              debug_bitrate_period_seconds.load());
  }

  void release_encoders() {
    stop_transmit_worker();
    stop_record_worker();
    // Anything that can still use imported capture buffers is retired here.
    if (ctx) mpp_destroy(ctx);
    slice_input.retired();
    ctx = nullptr;
    mpi = nullptr;
    if (tx_packet_buffer) mpp_buffer_put(tx_packet_buffer);
    if (input_buffer) mpp_buffer_put(input_buffer);
    if (group) mpp_buffer_group_put(group);
    if (cfg) mpp_enc_cfg_deinit(cfg);
    tx_packet_buffer = nullptr;
    input_buffer = nullptr;
    group = nullptr;
    cfg = nullptr;
    codec_header.clear();
  }

  void cleanup() {
    stop_ground_ae();
    release_encoders();
    if (capture_streaming) {
      v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
      retry_ioctl(capture_fd, VIDIOC_STREAMOFF, &type);
    }
    for (auto& buffer : capture_buffers) {
      if (buffer.imported) mpp_buffer_put(buffer.imported);
      if (buffer.dma_fd >= 0) close(buffer.dma_fd);
      if (buffer.data && buffer.data != MAP_FAILED)
        munmap(buffer.data, buffer.size);
    }
    capture_buffers.clear();
    if (frame_sync_fd >= 0) close(frame_sync_fd);
    frame_sync_fd = -1;
    frame_starts.fill(std::nullopt);
    if (capture_fd >= 0) close(capture_fd);
    capture_fd = -1;
    capture_stride = 0;
    capture_uv_offset = 0;
    capture_num_planes = 1;
    capture_streaming = false;
    synthetic_capture = false;
    synthetic_frame.clear();
    capture_sequence.reset();
    timestamp_flags.reset();
  }

  void stop() {
    running = false;
    if (thread.joinable()) thread.join();
  }

  RockchipMppStream& owner;
  std::shared_ptr<spdlog::logger> log;
  std::shared_ptr<openhd::RTPHelper> rtp;
  std::thread thread;
  std::atomic_bool running{false};
  std::atomic<int> pending_scale{-1};
  std::thread ground_ae_thread;
  std::atomic_bool ground_ae_running{false}, ground_ae_sampling{false};
  std::atomic<int> ground_luma{-1};
  Clock::time_point next_ground_sample{};
  std::atomic_bool rate_dirty{false};
  std::optional<openhd::detection::RockchipDetectionTap> detection_tap;
  bool detection_supported = false;
  std::atomic<int> detection_model{-1};
  std::atomic<int> orientation{0};
  std::atomic<int> applied_orientation{-1};
  int recorded_orientation = -1;
  std::atomic<int> bitrate_kbits{8000};
  std::atomic<int> requested_bitrate_kbits{8000};
  std::atomic<int> qp_min{5};
  std::atomic<int> qp_max{51};
  static constexpr bool intra_refresh_enabled = true;
  openhd::mpp::RecoveryCadence recovery;
  int startup_frames = 0;
  bool zero3w_avc = false;
  bool exposure_limit = false;
  openhd::mpp::ExposureStep exposure_step;
  int live_gop = 1;
  std::atomic_bool armed{false};
  std::atomic<int> record_mode{AIR_RECORDING_OFF};
  std::atomic_bool recording_enabled{false};
  std::atomic<uint64_t> record_epoch{0};
  std::atomic_bool record_worker_running{false};
  bool record_worker_available = false;
  std::thread record_thread;
  openhd::mpp::SlotQueue<RecordJob, record_slot_count> record_queue;
  std::array<MppBuffer, record_slot_count> record_inputs{};
  std::atomic_bool transmit_worker_running{false};
  std::thread transmit_thread;
  openhd::mpp::SlotQueue<TransmitJob, transmit_slot_count> transmit_queue;
  std::array<MppBuffer, transmit_slot_count> transmit_inputs{};
  std::atomic<uint64_t> transmit_drops{0};
  std::atomic<uint64_t> recording_drops{0};
  std::atomic_bool recording_encoder_initialized{false}, recording_has_output{false};
  std::atomic<uint64_t> diagnostic_tx_bytes{0}, diagnostic_tx_frames{0},
      diagnostic_tx_keyframes{0}, diagnostic_record_bytes{0},
      diagnostic_record_frames{0}, diagnostic_record_keyframes{0};
  std::atomic_bool record_rate_dirty{false};
  std::atomic<int> record_bitrate_kbits{40000};
  std::atomic<int> record_qp_min{4};
  std::atomic<int> record_qp_max{51};
  std::atomic<int> debug_noise_percent{0};
  std::atomic<int> debug_packet_loss_percent{0};
  std::atomic<int> debug_keyframe_loss_percent{0};
  std::atomic_bool transmitting_keyframe{false};
  std::atomic_bool force_keyframe_pending{false};
  std::atomic_bool debug_bitrate_sweep{false};
  std::atomic<int> debug_bitrate_min_kbits{2000};
  std::atomic<int> debug_bitrate_max_kbits{12000};
  std::atomic<int> debug_bitrate_period_seconds{10};
  int packet_loss_accumulator = 0;
  int keyframe_loss_accumulator = 0;
  uint32_t noise_prng = 0x4f484431U;
  std::atomic<int64_t> sweep_epoch_ms{0};
  uint64_t perf_window_bytes = 0;
  uint32_t perf_window_frames = 0;
  int64_t perf_capture_us = 0;
  int64_t perf_encode_us = 0;
  uint32_t perf_capture_samples = 0;
  uint32_t perf_encode_samples = 0;
  int64_t perf_frame_start_us = 0;
  uint32_t perf_frame_start_samples = 0;
  std::chrono::steady_clock::time_point perf_window_start =
      std::chrono::steady_clock::now();
  int capture_fd = -1;
  int frame_sync_fd = -1;
  struct FrameStart {
    uint32_t sequence;
    timespec timestamp;
  };
  std::array<std::optional<FrameStart>, 32> frame_starts{};
  uint32_t capture_num_planes = 1;
  uint32_t capture_stride = 0;
  size_t capture_uv_offset = 0;
  bool capture_streaming = false;
  bool synthetic_capture = false;
  std::vector<CaptureBuffer> capture_buffers;
  std::vector<uint8_t> synthetic_frame;
  MppCtx ctx = nullptr;
  MppApi* mpi = nullptr;
  MppEncCfg cfg = nullptr;
  MppBufferGroup group = nullptr;
  MppBuffer input_buffer = nullptr;
  MppBuffer tx_packet_buffer = nullptr;
  MppCtx record_ctx = nullptr;
  MppApi* record_mpi = nullptr;
  MppEncCfg record_cfg = nullptr;
  // MPP may consume ROI metadata after encode_put_frame returns, so its
  // backing storage must outlive the encode_context stack frame.
  MppEncROIRegion roi_region{};
  MppEncROICfg roi_cfg{};
  std::optional<Clock::time_point> record_time_origin;
  uint64_t record_timestamp_ms = 0;
  Clock::time_point record_capture_time;
  bool force_copy = [] {
    const char* value = std::getenv("OPENHD_MPP_FORCE_COPY");
    return value && std::strcmp(value, "1") == 0;
  }();
  openhd::mpp::CaptureSequence capture_sequence;
  std::optional<uint32_t> timestamp_flags;
  Clock::time_point current_capture_time = Clock::now();
  Clock::time_point pending_handoff_timestamp{};
  std::optional<double> current_capture_age_ms;
  std::optional<double> current_frame_start_age_ms;
  Clock::time_point last_latency_report = Clock::now();
  uint64_t capture_frames = 0;
  std::string last_diagnostic_state;
  uint64_t diagnostic_previous_drops = 0, diagnostic_previous_gaps = 0,
           diagnostic_previous_invalid = 0;
  uint64_t sequence_gaps = 0, invalid_capture_frames = 0;
  std::atomic<uint64_t> dma_frames{0}, copied_frames{0};
  openhd::mpp::LatencySamples capture_age_latency, copy_latency, encode_latency,
      output_callback_latency, dequeue_to_output_latency,
      capture_to_output_latency, recording_copy_latency,
      recording_queue_latency, recording_encode_latency,
      recording_write_latency, recording_writer_queue_latency, recording_total_latency;
  AsyncMatroskaRecorder record_muxer;
  std::vector<uint8_t> record_au;
  std::vector<uint8_t> record_header;
  std::vector<uint8_t> codec_header;
  std::vector<uint8_t> tx_bitstream;
  MppCodingType coding = MPP_VIDEO_CodingAVC;
  const bool is_x21;
  openhd::mpp::SliceInput slice_input;
  const bool subframe_enabled;
  std::optional<openhd::mpp::SlicePacket> last_slice_delivery;
  openhd::mpp::LatencySamples first_slice_latency, slice_output_span;
  RK_U32 width = 0, height = 0, hor_stride = 0, ver_stride = 0;
  RK_U32 capture_width = 0, capture_height = 0;
  int configured_fps = 30, configured_readout_mode = 0;
};

RockchipMppStream::RockchipMppStream(
    std::shared_ptr<CameraHolder> camera_holder,
    openhd::ON_ENCODE_FRAME_CB out_cb, bool subframe_requested)
    : CameraStream(std::move(camera_holder), std::move(out_cb)),
      m_impl(std::make_unique<Impl>(
          *this, openhd::log::create_or_get("mpp_stream"), subframe_requested)) {
  m_camera_holder->register_listener(
      [this]() { terminate_looping(); start_looping(); });
  m_camera_holder->register_video_bitrate_listener([this](int bitrate_kbits) {
    handle_change_bitrate_request({bitrate_kbits});
  });
  m_camera_holder->register_video_qp_listener([this](int min, int max) {
    m_impl->qp_min = min;
    m_impl->qp_max = max;
    m_impl->rate_dirty = true;
  });
  m_camera_holder->register_video_recording_listener(
      [this]() { m_impl->update_recording_snapshot(); });
  m_camera_holder->register_video_debug_listener(
      [this]() { m_impl->update_debug_snapshot(); });
  m_camera_holder->register_video_force_keyframe_listener(
      [this]() { m_impl->force_keyframe_pending = true; });
  m_camera_holder->register_video_orientation_listener(
      [this](int degree, int flip) { set_orientation(degree, flip); });
}

RockchipMppStream::~RockchipMppStream() {
  m_camera_holder->register_listener(nullptr);
  m_camera_holder->register_video_bitrate_listener(nullptr);
  m_camera_holder->register_video_qp_listener(nullptr);
  m_camera_holder->register_video_recording_listener(nullptr);
  m_camera_holder->register_video_debug_listener(nullptr);
  m_camera_holder->register_video_force_keyframe_listener(nullptr);
  m_camera_holder->register_video_orientation_listener(nullptr);
  terminate_looping();
}

void RockchipMppStream::start_looping() {
  if (m_impl->running.exchange(true)) return;
  m_impl->thread = std::thread([this]() { m_impl->run(); });
}

void RockchipMppStream::terminate_looping() { m_impl->stop(); }

bool RockchipMppStream::queue_output_scale(int height) {
  const auto& input = m_camera_holder->get_settings().streamed_video_format;
  if (!m_impl->running || !OHDPlatform::instance().is_zero3w() ||
      m_camera_holder->uses_hdmi_isp_scale() ||
      !m_camera_holder->supports_video_scale_height(height, input)) return false;
  m_impl->pending_scale = height;
  return true;
}

void RockchipMppStream::request_keyframe() {
  m_impl->force_keyframe_pending = true;
}

void RockchipMppStream::set_orientation(int rotation_degree, int flip) {
  m_impl->orientation = (rotation_degree / 90 << 2) | flip;
}

void RockchipMppStream::set_detection_model(int model) {
  m_impl->detection_model = model;
}

void RockchipMppStream::set_qp_limits(int minimum, int maximum) {
  m_impl->qp_min = minimum;
  m_impl->qp_max = maximum;
  m_impl->rate_dirty = true;
}

int RockchipMppStream::recording_setting() const {
  return m_impl->record_mode.load();
}

void RockchipMppStream::handle_change_bitrate_request(
    openhd::LinkActionHandler::LinkBitrateInformation lb) {
  const bool wave_auto = lb.automatic_allocation &&
      lb.transport == openhd::bandwidth::Transport::Wave;
  m_impl->requested_bitrate_kbits = std::clamp(
      lb.is_link_capacity_limit && !lb.automatic_allocation
          ? std::min(lb.recommended_encoder_bitrate_kbits,
                     m_camera_holder->get_settings().h26x_bitrate_kbits)
          : lb.recommended_encoder_bitrate_kbits,
      1000, m_camera_holder->allocation_limit_kbits(wave_auto));
  openhd::LinkActionHandler::instance().set_cam_info_bitrate(
      m_camera_holder->get_camera().index,
      static_cast<uint16_t>(m_impl->requested_bitrate_kbits.load()));
  openhd::log::get_default()->info(
      "Camera{} native MPP bitrate request: {} kbit/s{}",
      m_camera_holder->get_camera().index,
      m_impl->requested_bitrate_kbits.load(),
      m_impl->debug_bitrate_sweep.load() ? " (sweep active)" : "");
  if (!m_impl->debug_bitrate_sweep.load()) {
    m_impl->bitrate_kbits = m_impl->requested_bitrate_kbits.load();
    m_impl->rate_dirty = true;
  }
}

void RockchipMppStream::handle_update_arming_state(bool armed) {
  m_impl->armed = armed;
}
