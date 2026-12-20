#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace openhd::wb {
// Called on the Air worker. Each report counts at most once.
class AutoRate {
 public:
  using Clock = std::chrono::steady_clock;
  struct Target {
    int mcs;
    int width;
  };

  // Reserve airtime for bounded repairs and the reverse control channel
  // before the standard video FEC budget is calculated.
  static int video_budget(int available, bool active) {
    return active ? available * 95 / 100 : available;
  }

  static bool fresh(Clock::time_point now, Clock::time_point report) {
    return report != Clock::time_point{} && report <= now &&
           now - report < std::chrono::milliseconds(1500);
  }

  int fec_percent() const { return fec; }

  Target update(Clock::time_point now, Clock::time_point report,
                uint32_t expected, uint32_t missing, int current, int width,
                bool wide, bool congested) {
    using namespace std::chrono_literals;
    Target result{std::clamp(current, 0, 5), width};
    if (report == last) return result;
    if (report - last > 850ms) clean = poor = lighter = 0;
    last = report;
    if (expected < 20 || missing > expected) {
      clean = poor = lighter = 0;
      return result;
    }
    const auto loss = uint64_t(missing) * 1000 / expected;
    // Parity changes do not require retuning either radio. Raise protection
    // immediately, but release only one tier per ten consecutive good reports.
    const int needed = loss >= 80 ? 40 : loss >= 30 ? 30 : loss > 5 ? 20 : 10;
    if (needed >= fec) {
      fec = needed;
      lighter = 0;
    } else if (++lighter == 10) {
      fec -= 10;
      lighter = 0;
    }
    clean = loss <= 5 && !congested ? std::min(clean + 1, 15) : 0;
    poor = loss >= 40 ? std::min(poor + 1, 2) : 0;
    if (now < settle) return result;
    // Never queue a retry for an old width decision. Wait for fresh evidence.
    if (loss >= 120 || poor >= 2) {
      result.mcs = std::max(0, result.mcs - (loss >= 120 ? 2 : 1));
      if (width == 40 && result.mcs <= 2 && now >= narrow_after) {
        result.width = 20;
        widen_after = now + 15s;
      }
    } else if (clean >= 15) {
      if (result.mcs < 5) ++result.mcs;
      else if (width == 20 && wide && now >= widen_after) {
        result.width = 40;
        narrow_after = now + 2s;
        widen_after = now + 15s;
      }
    }
    if (result.width != width || result.mcs != current) {
      clean = poor = 0;
      settle = now + (result.width != width ? 1s : 400ms);
    }
    return result;
  }

 private:
  Clock::time_point last{}, settle{}, widen_after{}, narrow_after{};
  int clean = 0, poor = 0;
  int fec = 20, lighter = 0;
};
}  // namespace openhd::wb
