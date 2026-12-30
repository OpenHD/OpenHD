// On-device diagnostic for MPP partition output. No camera or radio required.
#include <rk_mpi.h>
#include <rk_venc_cfg.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../src/rockchip_stream_utils.h"

namespace {
using Clock = std::chrono::steady_clock;
using openhd::mpp::SlicePacket;

struct Encoder {
  MppCtx ctx{};
  MppApi* api{};
  MppEncCfg cfg{};
  MppBufferGroup group{};
  MppBuffer input{}, output{};
  MppFrame frame{};
  MppPacket packet{};

  ~Encoder() {
    if (frame) mpp_frame_deinit(&frame);
    if (packet) mpp_packet_deinit(&packet);
    if (ctx) mpp_destroy(ctx);
    if (input) mpp_buffer_put(input);
    if (output) mpp_buffer_put(output);
    if (group) mpp_buffer_group_put(group);
    if (cfg) mpp_enc_cfg_deinit(cfg);
  }
};

#define CHECK(call) do { if ((call) != MPP_OK) { \
  std::fprintf(stderr, "Failed %s\n", #call); return 1; \
} } while (false)

int probe(unsigned mode, bool reuse) {
  Encoder e;
  CHECK(mpp_create(&e.ctx, &e.api));
  CHECK(mpp_init(e.ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC));
  RK_S64 timeout = 250;
  CHECK(e.api->control(e.ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout));
  CHECK(mpp_enc_cfg_init(&e.cfg));
  CHECK(e.api->control(e.ctx, MPP_ENC_GET_CFG, e.cfg));
  constexpr int width = 1920, height = 1080, stride = 1088;
  const std::pair<const char*, int> config[] = {
      {"codec:type", MPP_VIDEO_CodingAVC}, {"prep:width", width},
      {"prep:height", height}, {"prep:hor_stride", width},
      {"prep:ver_stride", stride}, {"prep:format", MPP_FMT_YUV420SP},
      {"rc:mode", MPP_ENC_RC_MODE_CBR}, {"rc:fps_in_num", 60},
      {"rc:fps_out_num", 60}, {"rc:fps_in_denom", 1}, {"rc:fps_out_denom", 1},
      {"rc:bps_target", 12000000}, {"rc:bps_min", 11250000},
      {"rc:bps_max", 12750000}, {"h264:profile", 100}, {"h264:level", 42},
      {"h264:cabac_en", 1}};
  for (const auto& entry : config)
    CHECK(mpp_enc_cfg_set_s32(e.cfg, entry.first, entry.second));
  CHECK(mpp_enc_cfg_set_u32(e.cfg, "rc:max_reenc_times", 0));
  CHECK(mpp_enc_cfg_set_u32(e.cfg, "rc:drop_mode", 0));
  CHECK(mpp_enc_cfg_set_u32(e.cfg, "rc:super_mode", 0));
  CHECK(mpp_enc_cfg_set_u32(e.cfg, "split:mode", MPP_ENC_SPLIT_BY_CTU));
  CHECK(mpp_enc_cfg_set_u32(e.cfg, "split:arg",
                            openhd::mpp::live_slice_blocks(width, height, false)));
  CHECK(mpp_enc_cfg_set_u32(e.cfg, "split:out", mode));
  CHECK(e.api->control(e.ctx, MPP_ENC_SET_CFG, e.cfg));
  CHECK(mpp_buffer_group_get_internal(&e.group, MPP_BUFFER_TYPE_DRM));
  CHECK(mpp_buffer_get(e.group, &e.input, width * stride * 3 / 2));
  if (reuse) CHECK(mpp_buffer_get(e.group, &e.output, width * stride));
  void* data = mpp_buffer_get_ptr(e.input);
  if (!data) return 1;
  std::memset(data, 128, width * stride * 3 / 2);
  unsigned partial = 0, whole_multislice = 0;
  for (int i = 0; i < 5; ++i) {
    CHECK(mpp_frame_init(&e.frame));
    mpp_frame_set_width(e.frame, width);
    mpp_frame_set_height(e.frame, height);
    mpp_frame_set_hor_stride(e.frame, width);
    mpp_frame_set_ver_stride(e.frame, stride);
    mpp_frame_set_fmt(e.frame, MPP_FMT_YUV420SP);
    mpp_frame_set_buffer(e.frame, e.input);
    mpp_frame_set_pts(e.frame, i);
    if (reuse) {
      CHECK(mpp_packet_init_with_buffer(&e.packet, e.output));
      mpp_packet_set_length(e.packet, 0);
      CHECK(mpp_meta_set_packet(mpp_frame_get_meta(e.frame), KEY_OUTPUT_PACKET,
                                e.packet));
      e.packet = nullptr;
    }
    const auto start = Clock::now();
    CHECK(e.api->encode_put_frame(e.ctx, e.frame));
    mpp_frame_deinit(&e.frame);
    for (unsigned n = 0; ; ++n) {
      if (n >= 8) return 1;
      CHECK(e.api->encode_get_packet(e.ctx, &e.packet));
      const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
          Clock::now() - start);
      if (!e.packet) return 1;
      const auto len = mpp_packet_get_length(e.packet);
      const auto* bytes = static_cast<const uint8_t*>(mpp_packet_get_pos(e.packet));
      const bool part = mpp_packet_is_partition(e.packet);
      const bool soi = mpp_packet_is_soi(e.packet);
      const bool eoi = mpp_packet_is_eoi(e.packet);
      const auto kind = openhd::mpp::slice_packet(!n, part, soi, eoi, len != 0);
      if (kind == SlicePacket::Invalid || (len && !bytes)) return 1;
      if (kind == SlicePacket::Whole && openhd::mpp::avc_slices(bytes, len).second)
        ++whole_multislice;
      if (kind == SlicePacket::Last) ++partial;
      std::printf("%u,%d,%d,%u,%zu,%d,%d,%d,%lld\n", mode, reuse, i, n, len,
                  part, soi, eoi, static_cast<long long>(elapsed.count()));
      mpp_packet_deinit(&e.packet);
      if (kind != SlicePacket::More) break;
    }
  }
  std::fprintf(stderr, "Partitioned pictures %u/5, whole with two slices %u/5\n",
               partial, whole_multislice);
  return mode && !partial ? 77 : 0;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 3 || std::strlen(argv[1]) != 1 || !std::strchr("013", argv[1][0]) ||
      (std::strcmp(argv[2], "reuse") && std::strcmp(argv[2], "auto"))) {
    std::fprintf(stderr, "Usage %s 0|1|3 reuse|auto\n", argv[0]);
    return 1;
  }
  return probe(argv[1][0] - '0', !std::strcmp(argv[2], "reuse"));
}
