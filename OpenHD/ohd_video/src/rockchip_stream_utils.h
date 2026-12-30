#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace openhd::mpp {

// Both ROI layouts ship with rk_venc_cfg.h. Select by the member type.
// For pointer-based SDKs the encoder owns the region for the whole session.
template <typename Config, typename Region>
void set_single_roi(Config& config, Region& region) {
  if constexpr (std::is_array_v<decltype(config.regions)>)
    config.regions[0] = region;
  else
    config.regions = &region;
  config.number = 1;
}

// One scheduler for receiver bootstrap, periodic recovery and explicit IDRs.
// A requested recovery restarts the period, including during bootstrap.
class RecoveryCadence {
 public:
  void reset(unsigned period, unsigned fps, bool periodic = true) {
    periodic_ = periodic;
    period_ = std::max(1u, period);
    remaining_ = std::min(period_, 3 * std::max(1u, fps));
  }
  bool due(bool requested) {
    if (!periodic_) return requested;
    if (!requested && --remaining_ != 0) return false;
    remaining_ = period_;
    return true;
  }

 private:
  bool periodic_ = true;
  unsigned period_ = 1;
  unsigned remaining_ = 1;
};

struct IntraRefreshPlan {
  int extent;
  int block_size;
  int units;
  int sweep_frames;
  int gop;
  uint32_t idr_period;

  // An IDR starts a new refresh cycle. Overlap the last two coding blocks
  // at each strip boundary.
  std::optional<std::pair<int, int>> strip(int frame_in_idr_period) const {
    if (frame_in_idr_period <= 0) return std::nullopt;
    const int phase = (frame_in_idr_period - 1) % sweep_frames;
    const int step = units * block_size;
    const int first = phase * step;
    const int start = std::max(0, first - 2 * block_size);
    return std::pair{start, std::min(extent, first + step) - start};
  }
};

// At 1080p60 a 15 Mbit/s AVC IDR can otherwise take several frame
// periods to send. Restrict only the tested live format, within the
// operator's quality range. The recording encoder has its own RC.
inline int live_idr_qp_min(bool avc, int width, int height, int fps,
                           int kbits, int minimum, int maximum) {
  if (!avc || width != 1920 || height != 1080 || fps != 60 ||
      kbits > 15000 || maximum < minimum)
    return minimum;
  return std::clamp(27, minimum, maximum);
}

// Limit the initial burst while Zero 3W AVC rate control settles. Never
// extend this past nine pictures, even with a very slow intra-refresh sweep.
inline int live_startup_frames(bool zero3w, bool avc, int width, int height,
                               int fps, int kbits, int sweep_frames) {
  if (!zero3w || !avc || width != 1920 || height != 1080 || fps != 60 ||
      kbits != 12000)
    return 0;
  return std::clamp(sweep_frames, 0, 9);
}

inline int live_p_qp_min(bool limit, int minimum, int maximum) {
  if (!limit || maximum < minimum) return minimum;
  return std::clamp(32, minimum, maximum);
}

// Read 64 luma bytes from the dequeued V4L2 buffer. The encoder already
// holds the capture lease. No extra image copy, lookahead or frame queue.
inline std::optional<int> live_luma(const uint8_t* y, size_t bytes,
                                    size_t stride, unsigned width,
                                    unsigned height) {
  if (!y || width < 8 || height < 8 || stride < width || bytes / stride < height)
    return std::nullopt;
  int sum = 0;
  for (size_t row = 1; row < 16; row += 2)
    for (size_t col = 1; col < 16; col += 2)
      sum += y[(row * height / 16) * stride + col * width / 16];
  return (sum + 32) / 64;
}

// Limit TX bursts on a sudden exposure step for two pictures. Keep the
// normal rate controller in charge between steps, including after a resize.
class ExposureStep {
 public:
  bool observe(std::optional<int> value) {
    if (!value) {
      remaining_ = 0;
    } else if (previous_ &&
               (*value - *previous_ >= 6 || *previous_ - *value >= 6)) {
      remaining_ = 2;
    }
    previous_ = value;
    if (!remaining_) return false;
    --remaining_;
    return true;
  }
 private:
  std::optional<int> previous_;
  unsigned remaining_ = 0;
};

// Rockchip split:arg counts coding units. Two row-aligned slices, with
// the extra row in the first slice on odd heights.
inline unsigned live_slice_blocks(unsigned width, unsigned height, bool hevc) {
  const unsigned unit = hevc ? 32 : 16;
  return ((width + unit - 1) / unit) *
         ((height + 2 * unit - 1) / (2 * unit));
}

// Some MPP HALs accept split:out but still return a single complete packet.
// Check each picture independently, including IDRs and empty terminal EOIs.
enum class SlicePacket { Invalid, Whole, More, Last };
inline SlicePacket slice_packet(bool first, bool partition, bool soi, bool eoi,
                                bool has_bytes) {
  if (!partition)
    return first && has_bytes ? SlicePacket::Whole : SlicePacket::Invalid;
  if (soi != first || (!has_bytes && (first || !eoi)))
    return SlicePacket::Invalid;
  if (!eoi) return SlicePacket::More;
  return first ? SlicePacket::Whole : SlicePacket::Last;
}

struct AvcSlices {
  bool idr = false;
  size_t second = 0;
};

// The Zero 3W returns Annex B. Locate the next VCL NAL while checking for
// an IDR. Keep parameter sets and recovery SEI with the first slice. Never
// split on an emulation-prevention sequence or a trailing empty prefix.
inline AvcSlices avc_slices(const uint8_t* data, size_t size) {
  AvcSlices result;
  bool first = true;
  for (size_t pos = 2; pos + 2 < size;) {
    const auto* one = static_cast<const uint8_t*>(
        std::memchr(data + pos, 1, size - pos - 2));
    if (!one) break;
    pos = static_cast<size_t>(one - data) + 1;
    if (one[-2] || one[-1]) continue;
    const unsigned type = one[1] & 31;
    if (type != 1 && type != 5) continue;
    if (!first) {
      result.second = one - data - (one - data >= 3 && !one[-3] ? 3 : 2);
      break;
    }
    result.idr = type == 5;
    first = false;
  }
  return result;
}

inline IntraRefreshPlan intra_refresh_plan(int extent, bool h265, int units) {
  const int block = h265 ? 64 : 16;
  const int blocks = std::max(1, (extent + block - 1) / block);
  units = std::clamp(units, 1, blocks);
  const int sweep_frames = (blocks + units - 1) / units;
  // X20's default full-keyframe interval is separate from refresh density.
  // Leave room for a complete sweep when using very narrow strips.
  return {extent, block, units, sweep_frames, sweep_frames,
          static_cast<uint32_t>(std::max(300, sweep_frames + 1))};
}

// Rockit carries capture PTS in monotonic microseconds. Preserve the sensor
// timestamp instead of measuring latency only after the encoder returns data.
inline std::chrono::steady_clock::time_point capture_time_from_us(
    uint64_t pts, std::chrono::steady_clock::time_point now) {
  const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
      now.time_since_epoch()).count();
  if (now_us <= 0 || pts == 0 || pts > static_cast<uint64_t>(now_us) ||
      static_cast<uint64_t>(now_us) - pts > 30'000'000ULL)
    return now;  // Unknown/foreign clock domains must not corrupt telemetry.
  return std::chrono::steady_clock::time_point{
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::microseconds(pts))};
}

// A VENC access unit can start with SPS/PPS before its IDR slice.
inline bool annex_b_keyframe(const uint8_t* data, size_t size, bool h265) {
  for (size_t i = 0; i + 3 < size; ++i) {
    if (data[i] != 0 || data[i + 1] != 0) continue;
    const size_t nal = data[i + 2] == 1 ? i + 3 :
        (i + 4 < size && data[i + 2] == 0 && data[i + 3] == 1 ? i + 4 : size);
    if (nal >= size) continue;
    const int type = h265 ? (data[nal] >> 1) & 63 : data[nal] & 31;
    if (h265 ? type >= 16 && type <= 21 : type == 5) return true;
  }
  return false;
}

// Samples are bounded; percentiles describe the latest 512 observations.
class LatencySamples {
 public:
  void add(double milliseconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    samples_[count_++ % samples_.size()] = milliseconds;
  }

  std::vector<double> take() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<double> result(
        samples_.begin(), samples_.begin() + std::min(count_, samples_.size()));
    count_ = 0;
    std::sort(result.begin(), result.end());
    return result;
  }

  static double percentile(const std::vector<double>& sorted,
                           unsigned percent) {
    if (sorted.empty()) return 0;
    const size_t rank = (sorted.size() * std::min(percent, 100U) + 99) / 100;
    return sorted[rank ? rank - 1 : 0];
  }

 private:
  std::mutex mutex_;
  std::array<double, 512> samples_{};
  size_t count_ = 0;
};

struct Nv12Layout {
  size_t stride;
  size_t uv_offset;

  bool fits(size_t bytes, size_t width, size_t height) const {
    if (!width || !height || width % 2 || height % 2 || stride < width)
      return false;
    // Division avoids overflow on malformed driver metadata.
    return uv_offset <= bytes && height <= uv_offset / stride &&
           height / 2 <= (bytes - uv_offset) / stride;
  }

  // Byte offsets of the Y and UV origins, aligned to a 2x2 chroma sample.
  std::optional<std::pair<size_t, size_t>> centered_crop(
      size_t bytes, size_t input_width, size_t input_height,
      size_t output_width, size_t output_height) const {
    if (!fits(bytes, input_width, input_height) ||
        !output_width || output_width % 2 || output_width > input_width ||
        !output_height || output_height % 2 || output_height > input_height) {
      return std::nullopt;
    }
    const size_t left = (input_width - output_width) / 4 * 2;
    const size_t top = (input_height - output_height) / 4 * 2;
    return std::pair{top * stride + left, uv_offset + (top / 2) * stride + left};
  }

  bool matches(size_t encoder_stride, size_t encoder_rows) const {
    return stride && stride == encoder_stride &&
           uv_offset / stride == encoder_rows && uv_offset % stride == 0;
  }
};

class CaptureSequence {
 public:
  uint32_t observe(uint32_t sequence) {
    uint32_t missing = 0;
    if (last_) {
      const uint32_t delta = sequence - *last_;
      // Handle wrap, but don't report a driver reset as billions of drops.
      if (delta > 1 && delta < 0x80000000U) missing = delta - 1;
    }
    last_ = sequence;
    return missing;
  }
  void reset() { last_.reset(); }

 private:
  std::optional<uint32_t> last_;
};

// Slots remain reserved while the producer copies or the consumer encodes.
// Discarding queued work never releases a slot still used by either thread.
template <typename Job, size_t Capacity>
class SlotQueue {
 public:
  SlotQueue() { reset(); }

  void reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    free_.clear();
    ready_.clear();
    stopped_ = false;
    for (size_t i = 0; i < Capacity; ++i) free_.push_back(i);
  }

  std::optional<size_t> reserve() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || free_.empty()) return {};
    const size_t slot = free_.front();
    free_.pop_front();
    return slot;
  }

  bool publish(size_t slot, Job job) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) {
      free_.push_back(slot);
      return false;
    }
    ready_.emplace_back(slot, std::move(job));
    wake_.notify_one();
    return true;
  }

  std::optional<std::pair<size_t, Job>> wait(
      std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    wake_.wait_for(lock, timeout,
                   [this] { return stopped_ || !ready_.empty(); });
    if (ready_.empty()) return {};
    auto result = std::move(ready_.front());
    ready_.pop_front();
    return result;
  }

  void release(size_t slot) {
    std::lock_guard<std::mutex> lock(mutex_);
    free_.push_back(slot);
  }

  void discard_pending() {
    std::lock_guard<std::mutex> lock(mutex_);
    discard_locked();
  }

  void stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    discard_locked();
    wake_.notify_all();
  }

 private:
  void discard_locked() {
    for (const auto& job : ready_) free_.push_back(job.first);
    ready_.clear();
  }
  std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<size_t> free_;
  std::deque<std::pair<size_t, Job>> ready_;
  bool stopped_ = false;
};

}  // namespace openhd::mpp
