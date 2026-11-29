#pragma once

#include "openhd_detection_wire.hpp"
#include "rockchip_stream_utils.h"

#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>

namespace openhd::detection {

// A copy of a small sample is the only work done on the capture thread.
// The sidecar owns its input and cannot retain a V4L2 DMA buffer.
class RockchipDetectionTap {
 public:
  RockchipDetectionTap(size_t width, size_t height)
      : width_(width), height_(height),
        sample_width_(std::max<size_t>(2, (width * 320 / std::max(width, height)) & ~size_t{1})),
        sample_height_(std::max<size_t>(2, (height * 320 / std::max(width, height)) & ~size_t{1})),
        packet_(kFrameHeader + sample_width_ * sample_height_ * 3 / 2),
        socket_(socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)) {
    // Linux doubles SO_SNDBUF for accounting. Bound the pending samples.
    const int send_buffer = static_cast<int>(packet_.size() + 4096);
    if (socket_ >= 0) {
      setsockopt(socket_, SOL_SOCKET, SO_SNDBUF, &send_buffer,
                 sizeof(send_buffer));
    }
    std::memcpy(packet_.data(), kMagic, 4);
    write_le(packet_.data() + 12, width_, 2);
    write_le(packet_.data() + 14, height_, 2);
    write_le(packet_.data() + 16, sample_width_, 2);
    write_le(packet_.data() + 18, sample_height_, 2);
    for (size_t x = 0; x < sample_width_; ++x) {
      luma_columns_[x] = (2 * x + 1) * width_ / (2 * sample_width_);
      chroma_columns_[x] = ((x & ~size_t{1}) * width_ / sample_width_ &
                            ~size_t{1}) + (x & 1);
    }
  }

  ~RockchipDetectionTap() {
    if (socket_ >= 0) close(socket_);
  }
  RockchipDetectionTap(const RockchipDetectionTap&) = delete;
  RockchipDetectionTap& operator=(const RockchipDetectionTap&) = delete;

  void sample(const uint8_t* source, size_t bytes, mpp::Nv12Layout layout,
              std::chrono::steady_clock::time_point captured,
              uint8_t orientation) {
    if (socket_ < 0 || captured < next_sample_ ||
        !layout.fits(bytes, width_, height_)) return;
    next_sample_ = captured + std::chrono::milliseconds(200);
    if (!connected_) {
      const auto addr = address(kFrameSocket);
      if (connect(socket_, reinterpret_cast<const sockaddr*>(&addr),
                  sizeof(addr)) != 0) return;
      connected_ = true;
    }
    write_le(packet_.data() + 4, monotonic_ms(captured), 8);
    packet_[20] = orientation;
    auto* output = packet_.data() + kFrameHeader;
    for (size_t y = 0; y < sample_height_; ++y) {
      const auto* row =
          source + (2 * y + 1) * height_ / (2 * sample_height_) * layout.stride;
      for (size_t x = 0; x < sample_width_; ++x) *output++ = row[luma_columns_[x]];
    }
    const auto* chroma = source + layout.uv_offset;
    for (size_t y = 0; y < sample_height_ / 2; ++y) {
      const auto* row = chroma + y * height_ / sample_height_ * layout.stride;
      for (size_t x = 0; x < sample_width_; ++x) *output++ = row[chroma_columns_[x]];
    }
    if (send(socket_, packet_.data(), packet_.size(), MSG_DONTWAIT) < 0 &&
        errno != EAGAIN && errno != EWOULDBLOCK) {
      connected_ = false;
    }
  }

 private:
  const size_t width_, height_, sample_width_, sample_height_;
  std::vector<uint8_t> packet_;
  std::array<size_t, 320> luma_columns_{}, chroma_columns_{};
  const int socket_;
  bool connected_ = false;
  std::chrono::steady_clock::time_point next_sample_{};
};

}  // namespace openhd::detection
