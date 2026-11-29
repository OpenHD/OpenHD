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

inline constexpr char imx462_profile[] = "/etc/iqfiles/imx290_imx290_default.json";
inline constexpr char imx477_profile[] = "/etc/iqfiles/imx477_rpi-camera-hq_default.json";

bool available(const char* profile_path);
bool apply(const char* profile_path, const std::map<std::string, int>& settings,
           const std::string& changed = {});
}  // namespace zero3w_isp
