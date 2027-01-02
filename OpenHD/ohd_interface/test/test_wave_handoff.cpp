#include "wave_handoff.h"

#include <cassert>

int main() {
  wave::Handoff h;
  h.read(10, 15, 16, 1, 64);
  h.read(100, 105, 105, 2, 63);
  assert(h.peak == 64 && h.expired == 1 && h.residence.samples == 2);
  assert(h.publish_gap.longest.front().ns == 90);
  h.emitted(100, 101, 2);
  h.emitted(120, 122, 3);
  assert(h.output_gap.longest.front().ns == 20);
  h.reset_epoch();
  h.read(2000, 2010, 2020, 1, 1);
  h.emitted(2000, 2001, 1);
  assert(h.output_gap.samples == 1 && h.publish_gap.samples == 1);
  wave::Handoff::Metric m;
  for (uint32_t i = 1; i <= 100; ++i) m.add(10, 10 + i * 1000000ULL, i);
  m.add(5, 1, 0);
  assert(m.samples == 100 && m.over_ms == 100 && m.over_10ms == 91 &&
         m.over_100ms == 1);
  assert(m.longest.back().seq == 89 && m.longest.front().seq == 100);
}
