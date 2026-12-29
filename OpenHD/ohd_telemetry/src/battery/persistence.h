#pragma once
#include "include_json.hpp"
#include "settings.h"

namespace openhd::battery {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Slot, model, bus, address, channel,
                                   shunt_uohm)

inline Slots restore(const nlohmann::json& settings) {
  if (!settings.contains("batteries")) return defaults();
  const auto& data = settings.at("batteries");
  Slots slots{};
  if (!data.is_array() || data.size() != slots.size()) return {};
  for (unsigned i = 0; i < slots.size(); ++i) {
    const auto& row = data[i];
    for (const char* key :
         {"model", "bus", "address", "channel", "shunt_uohm"}) {
      if (!row.contains(key) || !row[key].is_number_integer() ||
          row[key] < -1 || row[key] > 1000000)
        return {};
    }
    row.get_to(slots[i]);
  }
  return resolve(slots, 65536) ? slots : Slots{};
}
}  // namespace openhd::battery
