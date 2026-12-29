#pragma once
#include <cmath>

#include "../mav_include.h"
#include "monitor.h"

namespace openhd::battery {
// Only advertise detected packs. Clear a lost or disabled pack for one
// sampling interval without continually advertising an absent default sensor.
inline Snapshot reportable(const Snapshot& previous, const Snapshot& current) {
  Snapshot result;
  for (const auto& sample : current) {
    if (sample.reading) result.push_back(sample);
  }
  for (const auto& old : previous) {
    if (!old.reading) continue;
    bool present = false;
    for (const auto& sample : result) {
      if (sample.id == old.id) present = true;
    }
    if (!present) result.push_back({old.id, std::nullopt});
  }
  return result;
}

inline mavlink_battery_status_t status(const Sample& sample) {
  mavlink_battery_status_t out{};
  out.id = sample.id;
  out.temperature = INT16_MAX;
  out.energy_consumed = -1;
  out.current_consumed = -1;
  out.battery_remaining = -1;
  out.current_battery = -1;
  for (int i = 0; i < 10; ++i) out.voltages[i] = UINT16_MAX;
  if (sample.reading) {
    out.voltages[0] = sample.reading->voltage_mv;
    const auto ca = std::lround(sample.reading->current_ma / 10.0);
    if (ca >= INT16_MIN && ca <= INT16_MAX) out.current_battery = ca;
  }
  return out;
}

inline mavlink_openhd_power_status_t primary(const Reading& value) {
  mavlink_openhd_power_status_t power{};
  power.voltage_mv = value.voltage_mv;
  power.current_ma =
      value.current_ma < INT16_MIN || value.current_ma > INT16_MAX
          ? -1
          : value.current_ma;
  return power;
}
}  // namespace openhd::battery
