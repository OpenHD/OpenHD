#pragma once

// Native, unbuffered camera fixture. The packet belongs to MPP until emit
// returns.
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <rk_mpi.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "../src/rockchip_stream_utils.h"

namespace wave_bench {

static void check(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "capture failed at %s\n", what);
    std::exit(1);
  }
}
static MppEncCfg configure(MppCtx ctx, MppApi* api, unsigned& startup) {
  using namespace openhd::mpp;
  RK_S64 timeout = 250;
  check(!api->control(ctx, MPP_SET_INPUT_TIMEOUT, &timeout) &&
            !api->control(ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout),
        "timeout");
  MppEncCfg cfg{};
  check(!mpp_enc_cfg_init(&cfg) && !api->control(ctx, MPP_ENC_GET_CFG, cfg),
        "cfg");
  auto set = [&](const char* name, int v) {
    check(!mpp_enc_cfg_set_s32(cfg, name, v), name);
  };
  auto setu = [&](const char* name, unsigned v) {
    check(!mpp_enc_cfg_set_u32(cfg, name, v), name);
  };
  set("codec:type", MPP_VIDEO_CodingAVC);
  set("prep:width", 1920);
  set("prep:height", 1080);
  set("prep:hor_stride", 1920);
  set("prep:ver_stride", 1080);
  set("prep:format", MPP_FMT_YUV420SP);
  set("rc:mode", MPP_ENC_RC_MODE_CBR);
  set("rc:fps_in_flex", 0);
  set("rc:fps_in_num", 60);
  set("rc:fps_in_denom", 1);
  set("rc:fps_out_flex", 0);
  set("rc:fps_out_num", 60);
  set("rc:fps_out_denom", 1);
  set("rc:stats_time", 1);
  set("rc:bps_target", 12000000);
  set("rc:bps_min", 10800000);
  set("rc:bps_max", 13200000);
  set("rc:qp_init", -1);
  set("rc:qp_ip", 0);
  auto plan = intra_refresh_plan(1080, false, 8);
  startup =
      std::getenv("WAVE_MPP_UNCAPPED_START")
          ? 0
          : live_startup_frames(true, true, 1920, 1080, 60, 12000, plan.gop);
  set("rc:qp_min", live_p_qp_min(startup != 0, 10, 51));
  set("rc:qp_max", 51);
  set("rc:qp_min_i", live_idr_qp_min(true, 1920, 1080, 60, 12000, 10, 51));
  set("rc:qp_max_i", 51);
  set("rc:refresh_mode", 0);
  set("rc:refresh_num", plan.units);
  set("rc:refresh_en", 1);
  set("rc:gop", plan.gop);
  set("h264:profile", 100);
  set("h264:level", 42);
  set("h264:cabac_en", 1);
  setu("rc:max_reenc_times", 0);
  setu("rc:super_mode", 0);
  setu("rc:drop_mode", 0);
  setu("split:mode", MPP_ENC_SPLIT_BY_CTU);
  setu("split:arg", live_slice_blocks(1920, 1080, false));
  setu("split:out", 0);
  check(!api->control(ctx, MPP_ENC_SET_CFG, cfg), "set cfg");
  MppEncHeaderMode header = MPP_ENC_HEADER_MODE_EACH_IDR;
  check(!api->control(ctx, MPP_ENC_SET_HEADER_MODE, &header), "header");
  return cfg;
}

template <class Emit>
static void capture_mpp(unsigned seconds, Emit emit) {
  using namespace std::chrono;
  int fd = open("/dev/video0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
  check(fd >= 0, "open video0");
  v4l2_format fmt{};
  fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
  auto& p = fmt.fmt.pix_mp;
  check(ioctl(fd, VIDIOC_G_FMT, &fmt) == 0 && p.width == 1920 &&
            p.height == 1080 && p.pixelformat == V4L2_PIX_FMT_NV12 &&
            p.num_planes == 1 && p.plane_fmt[0].bytesperline == 1920 &&
            p.plane_fmt[0].sizeimage == 3110400,
        "configured NV12 layout");
  MppCtx ctx{};
  MppApi* api{};
  check(!mpp_create(&ctx, &api) &&
            !mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC),
        "MPP");
  unsigned startup = 0;
  auto cfg = configure(ctx, api, startup);
  fprintf(stderr, "STARTUP_QP frames=%u\n", startup);
  v4l2_requestbuffers req{};
  req.type = fmt.type;
  req.memory = V4L2_MEMORY_MMAP;
  req.count = 4;
  check(
      ioctl(fd, VIDIOC_REQBUFS, &req) == 0 && req.count >= 2 && req.count <= 4,
      "buffers");
  MppBuffer dma[4]{};
  int handles[4]{};
  v4l2_plane plane{};
  v4l2_buffer b{};
  b.type = req.type;
  b.memory = req.memory;
  b.length = 1;
  b.m.planes = &plane;
  for (unsigned i = 0; i < req.count; i++) {
    b.index = i;
    check(ioctl(fd, VIDIOC_QUERYBUF, &b) == 0, "query");
    v4l2_exportbuffer exp{};
    exp.type = req.type;
    exp.index = i;
    exp.flags = O_CLOEXEC;
    check(ioctl(fd, VIDIOC_EXPBUF, &exp) == 0, "export");
    MppBufferInfo info{};
    info.type = MPP_BUFFER_TYPE_EXT_DMA;
    info.fd = handles[i] = exp.fd;
    info.size = plane.length;
    check(!mpp_buffer_import(&dma[i], &info), "import");
    check(ioctl(fd, VIDIOC_QBUF, &b) == 0, "queue");
  }
  check(ioctl(fd, VIDIOC_STREAMON, &req.type) == 0, "start");
  steady_clock::time_point first;
  unsigned frames = 0, gaps = 0, previous = 0;
  uint64_t bytes = 0;
  while (true) {
    pollfd ready{fd, POLLIN, 0};
    check(poll(&ready, 1, 1500) > 0 && ioctl(fd, VIDIOC_DQBUF, &b) == 0 &&
              b.index < req.count && !(b.flags & V4L2_BUF_FLAG_ERROR),
          "capture");
    const auto acquired = steady_clock::now();
    if (frames) gaps += b.sequence - previous - 1;
    previous = b.sequence;
    // Match the live Zero 3W P-picture limit for one refresh sweep.
    if (startup && frames == startup) {
      check(!mpp_enc_cfg_set_s32(cfg, "rc:qp_min",
                                 openhd::mpp::live_p_qp_min(false, 10, 51)) &&
                !api->control(ctx, MPP_ENC_SET_CFG, cfg),
            "restore minimum QP");
    }
    MppFrame frame{};
    check(!mpp_frame_init(&frame), "frame");
    mpp_frame_set_width(frame, 1920);
    mpp_frame_set_height(frame, 1080);
    mpp_frame_set_hor_stride(frame, 1920);
    mpp_frame_set_ver_stride(frame, 1080);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_buffer(frame, dma[b.index]);
    mpp_frame_set_pts(frame, frames);
    check(!api->encode_put_frame(ctx, frame), "put");
    mpp_frame_deinit(&frame);
    MppPacket pkt{};
    check(!api->encode_get_packet(ctx, &pkt) && pkt &&
              !mpp_packet_is_partition(pkt),
          "whole AU");
    auto now = steady_clock::now();
    if (!frames) first = now;
    check(ioctl(fd, VIDIOC_QBUF, &b) == 0, "requeue");
    auto elapsed = duration_cast<microseconds>(now - first).count();
    if (elapsed >= seconds * 1000000LL) {
      mpp_packet_deinit(&pkt);
      break;
    }
    auto n = mpp_packet_get_length(pkt);
    check(n && n <= 1048576, "size");
    emit(uint32_t(elapsed),
         static_cast<const uint8_t*>(mpp_packet_get_pos(pkt)), uint32_t(n),
         duration_cast<microseconds>(now - acquired).count());
    mpp_packet_deinit(&pkt);
    ++frames;
    bytes += n;
  }
  check(ioctl(fd, VIDIOC_STREAMOFF, &req.type) == 0, "stop");
  mpp_enc_cfg_deinit(cfg);
  mpp_destroy(ctx);
  for (unsigned i = 0; i < req.count; i++) {
    mpp_buffer_put(dma[i]);
    close(handles[i]);
  }
  close(fd);
  fprintf(stderr, "CAPTURE frames=%u v4l2_gaps=%u bytes=%llu kbits=%llu\n",
          frames, gaps, (unsigned long long)bytes,
          (unsigned long long)(bytes * 8 / seconds / 1000));
}
}  // namespace wave_bench
