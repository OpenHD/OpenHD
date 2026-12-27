#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>

#include "rc/ChannelMappingUtil.hpp"
#include "rc/SbusOutput.h"

namespace {
using Channels = std::array<uint16_t, 18>;
using Frame = std::array<uint8_t, 25>;

constexpr int SBUS_MIN = 172;   // 1000us
constexpr int SBUS_MID = 991;   // 1500us
constexpr int SBUS_MAX = 1811;  // 2000us

// Channels 1-16 are packed as 11 bits each, LSB first, after the start byte.
int analog(const Frame& frame, int channel) {
  int value = 0;
  for (int bit = 0; bit < 11; ++bit) {
    const int pos = (channel - 1) * 11 + bit;
    value |= ((frame[1 + pos / 8] >> (pos % 8)) & 1) << bit;
  }
  return value;
}
bool digital17(const Frame& frame) { return frame[23] & (1 << 0); }
bool digital18(const Frame& frame) { return frame[23] & (1 << 1); }
bool failsafe(const Frame& frame) { return frame[23] & (1 << 3); }

Frame frame_of(SbusOutput& output, bool stale = false) {
  return SbusOutput::build_frame(output.get_channels_copy(), stale);
}

void test_analog_channels() {
  Channels channels{};
  for (int i = 0; i < 18; ++i) channels[i] = 1000 + i * 50;
  const auto frame = SbusOutput::build_frame(channels, false);
  assert(frame[0] == 0x0F && frame[24] == 0x00);
  for (int i = 0; i < 16; ++i) {
    assert(analog(frame, i + 1) ==
           SBUS_MIN + i * 50 * (SBUS_MAX - SBUS_MIN) / 1000);
  }
  assert(!failsafe(frame));
}

void test_digital_channels() {
  Channels channels{};
  channels.fill(1000);
  for (const int pwm : {1000, 1024, 1025, 1100, 1500, 1501, 1900, 2000}) {
    const bool expected = pwm > 1500;
    channels[16] = pwm;
    channels[17] = 1000;
    auto frame = SbusOutput::build_frame(channels, false);
    assert(digital17(frame) == expected && !digital18(frame));
    channels[16] = 1000;
    channels[17] = pwm;
    frame = SbusOutput::build_frame(channels, false);
    assert(!digital17(frame) && digital18(frame) == expected);
  }
}

void test_defaults_before_first_message() {
  SbusOutput output;
  const auto frame = frame_of(output, true);
  for (int channel = 1; channel <= 16; ++channel) {
    assert(analog(frame, channel) == SBUS_MID);
  }
  assert(!digital17(frame) && !digital18(frame));
  assert(failsafe(frame));
}

void test_unassigned_channels_keep_their_value() {
  auto mapping = openhd::get_default_channel_mapping();
  mapping[0] = mapping[8] = mapping[16] = -1;
  Channels input{};
  input.fill(2000);

  // Never assigned: stay at the default.
  SbusOutput output;
  output.update_channels(openhd::remap_channels(input, mapping));
  auto frame = frame_of(output);
  assert(analog(frame, 1) == SBUS_MID && analog(frame, 9) == SBUS_MID);
  assert(!digital17(frame));
  assert(analog(frame, 2) == SBUS_MAX && analog(frame, 10) == SBUS_MAX);
  assert(digital18(frame));

  // Previously assigned: hold the last value, the same way for 1-8 and 9-18.
  input.fill(1000);
  output.update_channels(input);
  input.fill(2000);
  output.update_channels(openhd::remap_channels(input, mapping));
  frame = frame_of(output);
  assert(analog(frame, 1) == SBUS_MIN && analog(frame, 9) == SBUS_MIN);
  assert(!digital17(frame));
}

void test_ignored_values() {
  for (const int ignored : {0, UINT16_MAX - 1, UINT16_MAX}) {
    SbusOutput output;
    Channels channels{};
    channels.fill(1200);
    output.update_channels(channels);
    channels.fill(static_cast<uint16_t>(ignored));
    output.update_channels(channels);
    for (const auto value : output.get_channels_copy()) assert(value == 1200);
  }
}
}  // namespace

int main() {
  test_analog_channels();
  test_digital_channels();
  test_defaults_before_first_message();
  test_unassigned_channels_keep_their_value();
  test_ignored_values();
  std::cout << "SBUS output checks passed\n";
  return 0;
}
