#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace openhd::battery {

enum class Model { INA219, INA260, INA3221 };

struct Input {
  uint8_t id;
  Model model;
  unsigned bus;
  uint8_t address;
  uint8_t channel;  // 1-based
  unsigned shunt_uohm;
};

struct Reading {
  int voltage_mv;
  int current_ma;  // Positive for discharge when wired IN+ to the battery.
};

struct Sample {
  uint8_t id;
  std::optional<Reading> reading;
};

using Snapshot = std::vector<Sample>;
using Inputs = std::vector<Input>;

class Registers {
 public:
  virtual ~Registers() = default;
  virtual std::optional<uint16_t> read(uint8_t reg) = 0;
};

std::optional<Reading> measure(const Input& input, Registers& regs);
using Reader = std::optional<Reading> (*)(const Input&);
std::optional<Reading> read_linux(const Input& input);
Snapshot poll(const Inputs& inputs, Reader read = read_linux);

}  // namespace openhd::battery
