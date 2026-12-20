#pragma once

#include <algorithm>
#include <array>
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

  // Packets discarded by the sender never appear in the receiver's loss
  // window. Use the actual camera target, which may be below radio capacity.
  void observe_queue(Clock::time_point now, int dropped, int camera_kbits) {
    using namespace std::chrono_literals;
    if (dropped > 0) {
      recover_after = now + 10s;
      if (now < queue_settle || camera_kbits <= 0) return;
      if (now >= count_until) {
        count_until = now + 3s;
        queue_drops = 0;
      }
      queue_drops += dropped;
      if (queue_drops < 2) return;
      const int current = queue_cap ? std::min(camera_kbits, queue_cap)
                                    : camera_kbits;
      if (current > 2000) {
        recovery_target = std::max(recovery_target, current);
        queue_cap = std::max(2000, current * 9 / 10);
      }
      queue_drops = 0;
      queue_settle = now + 2s;
    } else if (queue_cap && now >= recover_after) {
      queue_cap += 1000;
      if (queue_cap >= recovery_target) queue_cap = recovery_target = 0;
      recover_after = now + 5s;
    }
  }

  int limit_video(int capacity) {
    // A lower radio budget can mask queue pressure without resolving it.
    // Keep recovery gradual up to the highest budget seen during backoff.
    if (queue_cap) recovery_target = std::max(recovery_target, capacity);
    return queue_cap ? std::min(capacity, queue_cap) : capacity;
  }

  Target update(Clock::time_point now, Clock::time_point report,
                uint32_t expected, uint32_t missing, int current, int width,
                bool wide, bool congested, bool burst = false) {
    using namespace std::chrono_literals;
    Target result{std::clamp(current, 0, 5), width};
    // A worker tick between reports may be the only indication of a
    // dropped frame. Preserve that veto until the next fresh report.
    pending_congestion |= congested;
    // Repair requests can arrive between reports or during sparse video.
    // Raise the parity floor without counting another loss sample.
    if (burst) {
      fec = std::max(fec, 30);
      clean = 0;
      if (fec == 30) lighter = 0;
    }
    if (report == last) return result;
    congested = pending_congestion;
    pending_congestion = false;
    if (report - last > 850ms) clean = poor = lighter = 0;
    last = report;
    if (expected < 20 || missing > expected) {
      clean = poor = lighter = 0;
      return result;
    }
    const auto loss = uint64_t(missing) * 1000 / expected;
    const bool low_loss = uint64_t(missing) * 200 <= expected;
    // Parity changes do not require retuning either radio. Raise protection
    // immediately, but release only one tier per ten consecutive good reports.
    const int needed = loss >= 80 ? 40 : (burst || loss >= 30) ? 30
                                      : !low_loss ? 20 : 10;
    if (needed >= fec) {
      fec = needed;
      lighter = 0;
    } else if (++lighter == 10) {
      fec -= 10;
      lighter = 0;
    }
    clean = low_loss && !congested && !burst ? std::min(clean + 1, 15) : 0;
    poor = loss >= 40 ? std::min(poor + 1, 2) : 0;
    if (now < settle) return result;
    // Never queue a retry for an old width decision. Wait for fresh evidence.
    if (loss >= 120 || poor >= 2) {
      result.mcs = std::max(0, result.mcs - (loss >= 120 ? 2 : 1));
      // A marginal MCS can look perfect one step lower. Back off only
      // the failed MCS at this width, without slowing any downward step.
      if (result.mcs < current && current <= 5) {
        auto& gate = retry[width == 40][current];
        gate.delay = now < gate.until + 15s && gate.delay.count()
                         ? std::min(gate.delay * 2, 20s) : 5s;
        gate.until = now + gate.delay;
      }
      if (width == 40 && result.mcs <= 2 && now >= narrow_after) {
        result.width = 20;
        widen_after = now + 15s;
      }
    } else if (clean >= 15) {
      // After a fallback, retry the familiar 40 MHz MCS 2 profile
      // without requiring a clean MCS 5 link on the narrow channel.
      if (width == 20 && wide && widen_after != Clock::time_point{} &&
          now >= widen_after && result.mcs >= 2 && now >= retry[1][2].until) {
        result.width = 40;
        result.mcs = 2;
        narrow_after = now + 2s;
        widen_after = now + 15s;
      } else if (result.mcs < 5) {
        if (now >= retry[width == 40][result.mcs + 1].until) ++result.mcs;
      } else if (width == 20 && wide && widen_after == Clock::time_point{}) {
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
  Clock::time_point queue_settle{}, count_until{}, recover_after{};
  int queue_drops = 0, queue_cap = 0, recovery_target = 0;
  struct RetryGate {
    Clock::time_point until{};
    std::chrono::seconds delay{};
  };
  std::array<std::array<RetryGate, 6>, 2> retry{};
  Clock::time_point last{}, settle{}, widen_after{}, narrow_after{};
  bool pending_congestion = false;
  int clean = 0, poor = 0;
  int fec = 20, lighter = 0;
};
}  // namespace openhd::wb
