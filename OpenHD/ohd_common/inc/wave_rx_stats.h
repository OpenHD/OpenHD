#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace openhd::wave_rx {
using Snapshot = std::array<uint8_t, 56>;
inline std::mutex guard;
inline Snapshot latest{};
inline std::chrono::steady_clock::time_point updated{};
inline void publish(const Snapshot& snapshot) {
  std::lock_guard<std::mutex> lock(guard);
  latest = snapshot;
  updated = std::chrono::steady_clock::now();
}
inline bool read(Snapshot& out) {
  std::lock_guard<std::mutex> lock(guard);
  if (latest[0] == 0 || std::chrono::steady_clock::now() - updated >
                            std::chrono::milliseconds(750))
    return false;
  out = latest;
  return true;
}

// Local radio counters are sampled independently of WVR1/WVT1. Forward each
// sample at most once, even when the telemetry timer runs faster.
using Diagnostics = std::array<uint8_t, 44>;
using Report = std::array<uint8_t, 56>;
inline std::array<uint32_t, 3> local{};
inline std::chrono::steady_clock::time_point counted{};
inline void publish_local(uint32_t rejected, uint32_t expired,
                          uint32_t congested) {
  std::lock_guard<std::mutex> lock(guard);
  local = {rejected, expired, congested};
  counted = std::chrono::steady_clock::now();
}
inline Diagnostics pending{};
inline std::chrono::steady_clock::time_point sampled{};
inline bool publish_diagnostics(const Diagnostics& d) {
  if (d[0] != 'W' || d[1] != 'V' || d[2] != 'D' || d[3] != '1' || !d[4] ||
      d[6] > 1 || d[7] || !(d[8] | d[9]) || d[9] > 15)
    return false;
  std::lock_guard<std::mutex> lock(guard);
  pending = d;
  sampled = std::chrono::steady_clock::now();
  return true;
}
inline size_t take(Report& out) {
  std::lock_guard<std::mutex> lock(guard);
  if (!pending[0] || std::chrono::steady_clock::now() - sampled >
                         std::chrono::milliseconds(1500))
    return 0;
  std::copy(pending.begin(), pending.end(), out.begin());
  pending[0] = 0;
  if (counted == std::chrono::steady_clock::time_point{} ||
      std::chrono::steady_clock::now() - counted >
          std::chrono::milliseconds(1500))
    return pending.size();
  out[3] = '2';
  for (size_t i = 0; i < local.size(); ++i)
    for (unsigned j = 0; j < 4; ++j)
      out[44 + i * 4 + j] = uint8_t(local[i] >> (8 * j));
  return out.size();
}
}  // namespace openhd::wave_rx
