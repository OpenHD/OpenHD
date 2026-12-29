#pragma once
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
}  // namespace openhd::wave_rx
