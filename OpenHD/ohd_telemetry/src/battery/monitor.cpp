#include "monitor.h"

#include <cmath>

namespace openhd::battery {
namespace {
int signed_word(uint16_t word) {
  return word < 0x8000 ? word : static_cast<int>(word) - 65536;
}
}  // namespace

// TI register maps, see docs/battery-monitor.md. Use direct measurements,
// never write calibration, alert or operating-mode registers.
std::optional<Reading> measure(const Input& input, Registers& regs) {
  const auto config = regs.read(0);
  if (!config || (*config & 7) != 7) return std::nullopt;
  const bool triple = input.model == Model::INA3221;
  if (input.channel < 1 || input.channel > (triple ? 3 : 1))
    return std::nullopt;
  if (input.model == Model::INA219) {
    // No ID registers. Require the legacy 32 V / 320 mV continuous profile.
    if (*config != 0x399f) return std::nullopt;
  } else {
    const auto manufacturer = regs.read(0xfe);
    const auto die = regs.read(0xff);
    if (!manufacturer || *manufacturer != 0x5449 || !die ||
        (*die >> 4) != (triple ? 0x322 : 0x227))
      return std::nullopt;
    if (triple && !(*config & (0x8000u >> input.channel))) return std::nullopt;
  }

  const uint8_t bus_reg = 2 * input.channel;
  const auto voltage = regs.read(bus_reg);
  const auto sense = regs.read(bus_reg - 1);
  if (!voltage || !sense) return std::nullopt;
  if (input.model == Model::INA260) {
    if (*voltage > 28800) return std::nullopt;
    return Reading{static_cast<int>(std::lround(*voltage * 1.25)),
                   static_cast<int>(std::lround(signed_word(*sense) * 1.25))};
  }
  if (!input.shunt_uohm) return std::nullopt;
  const int mv = (*voltage >> 3) * (triple ? 8 : 4);
  if (mv > 26000) return std::nullopt;
  if (triple && ((*sense | *voltage) & 7)) return std::nullopt;
  const int uv =
      triple ? signed_word(*sense) / 8 * 40 : signed_word(*sense) * 10;
  return Reading{mv,
                 static_cast<int>(std::lround(uv * 1000.0 / input.shunt_uohm))};
}

Snapshot poll(const Inputs& inputs, Reader read) {
  Snapshot result;
  result.reserve(inputs.size());
  for (const auto& input : inputs) result.push_back({input.id, read(input)});
  return result;
}
}  // namespace openhd::battery
