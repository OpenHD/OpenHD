#pragma once

#include <algorithm>
#include <atomic>
#include <charconv>
#include <string_view>

namespace openhd::wave_mtu {
// One negotiated Air transport per process. Workers inherit the bound via
// their private argv, before constructing either RTP packetizer.
inline std::atomic<unsigned> limit{1496};
inline int clamp(int requested) {
  return std::min(requested, static_cast<int>(limit.load()));
}
inline bool parse(std::string_view arg) {
  constexpr std::string_view prefix = "--rtp-limit=";
  if (arg.substr(0, prefix.size()) != prefix) return false;
  arg.remove_prefix(prefix.size());
  unsigned n = 0;
  auto end = arg.data() + arg.size();
  auto result = std::from_chars(arg.data(), end, n);
  if (result.ec != std::errc{} || result.ptr != end || n < 564 || n > 1496)
    return false;
  limit.store(n);
  return true;
}
}  // namespace openhd::wave_mtu
