#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace openhd::ground_ae {
enum class Region { Ground, Center };

// For ground priority sample the lower 45% of the displayed image. Center
// metering uses the central 80% of the image. Both ignore the outer columns.
// Only 800 bytes are examined, independent of video resolution.
inline int meter(const uint8_t* luma, size_t bytes, int stride, int width,
                 int height, int orientation, Region region = Region::Ground) {
  if (!luma || width < 40 || height < 40 || stride < width ||
      bytes < static_cast<size_t>(stride) * height) return -1;
  const int rotation = orientation >> 2;
  if (region == Region::Ground && rotation != 0 && rotation != 2) return -1;
  const bool invert_y = (rotation == 2) ^ ((orientation & 2) != 0);
  unsigned histogram[256]{};
  for (int row = 0; row < 20; ++row) {
    int y = region == Region::Ground
                ? height * (2000 + 45 * (2 * row + 1)) / 4000
                : height * (400 + 80 * (2 * row + 1)) / 4000;
    if (invert_y) y = height - 1 - y;
    for (int col = 0; col < 40; ++col) {
      const int x = width * (800 + 80 * (2 * col + 1)) / 8000;
      ++histogram[luma[static_cast<size_t>(y) * stride + x]];
    }
  }
  // Reject the darkest and brightest 10%: lamps/reflections and isolated
  // black objects should not determine exposure by themselves.
  unsigned rank = 0, count = 0, sum = 0;
  for (unsigned value = 0; value < 256; ++value) {
    const unsigned end = rank + histogram[value];
    const unsigned begin_kept = std::max(rank, 80U);
    const unsigned end_kept = std::min(end, 720U);
    if (end_kept > begin_kept) {
      count += end_kept - begin_kept;
      sum += (end_kept - begin_kept) * value;
    }
    rank = end;
  }
  return count ? static_cast<int>((sum + count / 2) / count) : -1;
}

class Controller {
 public:
  void reset() { filtered = -1; }
  // V4L2 AUTO_EXPOSURE_BIAS menu 0..16 maps -2..+2 EV, quarter stops.
  // Called at most once per 800 ms; never wind up while no frame is arriving.
  int update(int luma, int current) {
    current = std::clamp(current, 0, 16);
    if (luma < 0 || luma > 255) return current;
    filtered = filtered < 0 ? luma : filtered * .5 + luma * .5;
    if (filtered < 97) return std::min(16, current + 1);
    if (filtered > 113) return std::max(0, current - 1);
    return current;
  }
 private:
  double filtered = -1;
};

struct ExposureSettings {
  int mode = 0;
  int profile = 0;
  int shutter_us = 1000;
  int gain_percent = 100;

  bool operator==(const ExposureSettings& rhs) const {
    return mode == rhs.mode && profile == rhs.profile &&
           shutter_us == rhs.shutter_us && gain_percent == rhs.gain_percent;
  }
};

struct Exposure {
  // Standard V4L2 exposure units (100 us) and this camera's Q8.8 gain.
  int shutter = 10;
  int gain = 256;
};

inline Exposure fixed_rate_exposure(int luma, Exposure current, int profile) {
  constexpr int target = 105;
  constexpr int black = 16;
  constexpr int min_gain = 256;
  constexpr int max_gain = 2048;
  constexpr int gain_step = 16;
  const int max_shutter = profile == 1 ? 20 : 40;
  if (luma < 0 || luma > 255) return current;
  const bool in_band = std::abs(luma - target) <= 8;
  if (in_band && current.shutter <= max_shutter) return current;
  // Correct brightness in bounded steps. Use shutter first within the cap,
  // then raise gain. The sensor always keeps its selected frame duration.
  double brightness_ratio = 1.0;
  if (!in_band) {
    brightness_ratio = std::clamp(
        std::pow(double(target - black) / std::max(4, luma - black), 1.5),
        0.6, 1.8);
  }
  const double desired = current.shutter * current.gain * brightness_ratio;
  const int shutter = std::clamp(int(std::lround(desired / min_gain)), 1,
                                 max_shutter);
  const int gain = std::clamp(
      int(std::lround(desired / (shutter * gain_step))) * gain_step,
      min_gain, max_gain);
  return {shutter, gain};
}
}  // namespace openhd::ground_ae
