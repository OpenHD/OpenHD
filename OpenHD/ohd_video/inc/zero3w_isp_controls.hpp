#pragma once

#include <array>
#include <map>
#include <string>

namespace zero3w_isp {
struct Control {
  const char* id;
  int minimum;
  int maximum;
  int default_value;
};

inline constexpr std::array<Control, 7> controls{{
    {"ISP_AE_MODE", 0, 1, 0},
    {"ISP_AE_PROFILE", 0, 2, 0},
    {"ISP_EXPOSURE_US", 100, 4000, 1000},
    {"ISP_GAIN", 100, 800, 100},
    {"ISP_WB_AUTO", 0, 1, 1},
    {"ISP_WB_K", 2000, 10000, 6500},
    {"ISP_GAMMA", 0, 200, 0},
}};

bool available();
bool apply(const std::map<std::string, int>& settings, const std::string& changed = {});
}  // namespace zero3w_isp
