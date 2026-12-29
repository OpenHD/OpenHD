#pragma once

#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace openhd::wave {
struct Profile {
  bool air;
  const char* bandwidth;
};

inline Profile service_profile() {
  auto required = [](const char* key) -> std::string_view {
    const char* value = std::getenv(key);
    if (!value || !*value) throw std::invalid_argument(key);
    return value;
  };
  auto number = [&](const char* key, unsigned min, unsigned max) {
    auto s = required(key);
    unsigned n = 0;
    const auto end = s.data() + s.size();
    auto result = std::from_chars(s.data(), end, n);
    if (result.ec != std::errc{} || result.ptr != end || n < min || n > max)
      throw std::invalid_argument(key);
    return n;
  };
  const auto role = required("WAVE_ROLE");
  if (role != "air" && role != "ground" && role != "passive")
    throw std::invalid_argument("WAVE_ROLE");
  if (const char* ctl = std::getenv("OPENHD_WAVE_RUNTIME");
      ctl && std::string_view(ctl) == "1") {
    number("WAVE_CHANNEL", 1, 196);
    number("WAVE_POWER_INDEX", 0, 63);
  }
  const auto offset = number("WAVE_OFFSET", 0, 2);
  number("OPENHD_WAVE_MCS", 0, 5);
  number("OPENHD_WAVE_FEC", 0, 2);
  if (std::getenv("OPENHD_WAVE_MAX_KBITS")) {
    if (role != "air" || !offset)
      throw std::invalid_argument("SmartLink requires Air and HT40");
    number("OPENHD_WAVE_MAX_KBITS", 1000, 30000);
  }
  if (std::getenv("OPENHD_WAVE_LOSS_BP"))
    number("OPENHD_WAVE_LOSS_BP", 0, 1000);
  return {role == "air", offset ? "40" : "20"};
}
}  // namespace openhd::wave
