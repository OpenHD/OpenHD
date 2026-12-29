#pragma once
#include <array>
#include <optional>

#include "monitor.h"

namespace openhd::battery {
struct Slot {
  int model = 0;
  int bus = -1;
  int address = 0x40;
  int channel = 1;
  int shunt_uohm = 100000;
};
using Slots = std::array<Slot, 3>;
inline Slots defaults() {
  return {Slot{219}, Slot{0, -1, 0x40, 2}, Slot{0, -1, 0x40, 3}};
}

// Disabled slots can be staged one field at a time over MAVLink.
inline std::optional<Inputs> resolve(const Slots& slots, unsigned board_bus) {
  Inputs result;
  for (unsigned id = 0; id < slots.size(); ++id) {
    const auto& s = slots[id];
    if (s.bus < -1 || s.bus > 65535 || s.address < 0x40 || s.address > 0x4f ||
        s.channel < 1 || s.channel > 3 || s.shunt_uohm < 1 ||
        s.shunt_uohm > 1000000)
      return std::nullopt;
    Model model;
    switch (s.model) {
      case 0:
        continue;
      case 219:
        model = Model::INA219;
        break;
      case 260:
        model = Model::INA260;
        break;
      case 3221:
        model = Model::INA3221;
        break;
      default:
        return std::nullopt;
    }
    if (model == Model::INA3221 ? s.address > 0x43 : s.channel != 1)
      return std::nullopt;
    const unsigned bus = s.bus < 0 ? board_bus : static_cast<unsigned>(s.bus);
    for (const auto& other : result) {
      if (other.bus == bus && other.address == s.address &&
          (other.model != model || other.channel == s.channel))
        return std::nullopt;
    }
    result.push_back(
        {static_cast<uint8_t>(id), model, bus, static_cast<uint8_t>(s.address),
         static_cast<uint8_t>(s.channel), static_cast<unsigned>(s.shunt_uohm)});
  }
  return result;
}
}  // namespace openhd::battery
