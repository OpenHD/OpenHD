#pragma once
#include <fstream>

// Ascent VRX Pro only. Kestrel's vrx_pro BSP documents the 1.8 V SARADC,
// 16:1 divider and 300 mV correction. Never infer cell count or current.
namespace openhd {
template <class Sample>
int ascent_supply_mv(Sample sample) {
  int sum = 0;
  for (int i = 0; i < 10; ++i) {
    const int raw = sample();
    if (raw <= 0 || raw >= 1023) return -1;
    sum += raw * 1800 / 1024;
  }
  const int mv = (sum * 16 + 5) / 10 - 300;
  return mv > 0 ? mv : -1;
}

inline int read_ascent_supply_mv() {
  return ascent_supply_mv([] {
    std::ifstream input("/sys/bus/iio/devices/iio:device0/in_voltage5_raw");
    int raw;
    return (input >> raw) ? raw : -1;
  });
}
}  // namespace openhd
