#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>

namespace wave {
// Owned by the RX thread. Report only after join. No payloads, dynamic
// allocation or logging in the packet path. Times are local CLOCK_MONOTONIC.
struct Handoff {
  struct Sample {
    uint64_t end = 0, ns = 0;
    uint32_t seq = 0;
  };
  struct Metric {
    uint64_t samples = 0, over_ms = 0, over_10ms = 0, over_100ms = 0;
    std::array<Sample, 12> longest{};

    void add(uint64_t start, uint64_t end, uint32_t seq) {
      if (end < start) return;
      const auto elapsed = end - start;
      ++samples;
      over_ms += elapsed >= 1000000;
      over_10ms += elapsed >= 10000000;
      over_100ms += elapsed >= 100000000;
      if (elapsed <= longest.back().ns) return;
      size_t i = longest.size() - 1;
      while (i && elapsed > longest[i - 1].ns) {
        longest[i] = longest[i - 1];
        --i;
      }
      longest[i] = {end, elapsed, seq};
    }

    void report(unsigned stream, const char* metric) const {
      if (!samples) return;
      std::fprintf(stderr,
                   "Wave handoff stream=%u metric=%s samples=%llu ge1=%llu "
                   "ge10=%llu ge100=%llu max_us=%llu\n",
                   stream, metric, (unsigned long long)samples,
                   (unsigned long long)over_ms, (unsigned long long)over_10ms,
                   (unsigned long long)over_100ms,
                   (unsigned long long)(longest.front().ns / 1000));
      for (const auto& s : longest) {
        if (s.ns < 1000000) break;
        std::fprintf(stderr,
                     "Wave interval stream=%u metric=%s end_us=%llu "
                     "duration_us=%llu seq=%u\n",
                     stream, metric, (unsigned long long)(s.end / 1000),
                     (unsigned long long)(s.ns / 1000), s.seq);
      }
    }
  };

  Metric publish_gap, residence, callback, output_gap;
  uint64_t last_publish = 0, last_output = 0, expired = 0;
  uint32_t peak = 0;

  void reset_epoch() { last_publish = last_output = 0; }

  void read(uint64_t published, uint64_t now, uint64_t deadline,
            uint32_t seq, uint32_t depth) {
    peak = std::max(peak, depth);
    expired += now >= deadline;
    residence.add(published, now, seq);
    if (last_publish) publish_gap.add(last_publish, published, seq);
    last_publish = published;
  }

  void emitted(uint64_t start, uint64_t end, uint32_t seq) {
    if (last_output) output_gap.add(last_output, start, seq);
    last_output = start;
    callback.add(start, end, seq);
  }

  void report(unsigned stream) const {
    if (!residence.samples && !callback.samples) return;
    std::fprintf(stderr, "Wave handoff stream=%u peak=%u expired=%llu\n",
                 stream, peak, (unsigned long long)expired);
    publish_gap.report(stream, "publish_gap");
    residence.report(stream, "residence");
    callback.report(stream, "callback");
    output_gap.report(stream, "output_gap");
  }
};
}  // namespace wave
