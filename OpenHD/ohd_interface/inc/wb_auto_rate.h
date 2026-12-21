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

  static constexpr Target fallback{0, 20};
  enum class Mode { Manual, Tracking, Fallback };

  // A quiet receiver is not permission to restore a faster manual profile.
  // Never take control before Ground has opted in.
  Mode mode(Clock::time_point now, Clock::time_point report,
            bool eligible, bool manual) {
    if (!eligible || manual) {
      *this = {};
      return Mode::Manual;
    }
    if (fresh(now, report)) {
      engaged = true;
      return Mode::Tracking;
    }
    if (!engaged) return Mode::Manual;
    reset_evidence();
    fec = 40;
    widen_after = now + std::chrono::seconds(15);
    return Mode::Fallback;
  }

  // Starting thresholds for 20 MHz. Either metric may veto a rate.
  // Use 3 dB of extra margin to step up or to double channel width.
  static int ceiling(int rssi, int snr, int margin) {
    constexpr int power[] = {-84, -79, -74, -69, -64};
    constexpr int quality[] = {8, 12, 16, 20, 24};
    int mcs = 0;
    while (mcs < 5 && (rssi == -128 || rssi >= power[mcs] + margin) &&
           (snr == -128 || snr >= quality[mcs] + margin)) ++mcs;
    return mcs;
  }

  int fec_percent() const { return fec; }

  // Width changes are asynchronous. If the worker was busy or the radio
  // rolled back, keep requesting the safer width until it is observed.
  // A recent attempt to widen must never delay the first downshift.
  int requested_width(Clock::time_point now, int actual, int target) {
    if (actual != 40) {
      narrow_retry = {};
      return target;
    }
    if (target == 20 || narrow_retry != Clock::time_point{}) {
      if (now >= narrow_retry) {
        narrow_retry = now + std::chrono::seconds(2);
        return 20;
      }
    }
    return actual;
  }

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
                bool wide, bool congested, bool burst = false,
                int rssi = -128, int snr = -128) {
    using namespace std::chrono_literals;
    Target result{std::clamp(current, 0, 5), width};
    // A worker tick between reports may be the only indication of a
    // dropped frame. Preserve that veto until the next fresh report.
    pending_congestion |= congested;
    // Repair requests can arrive between reports or during sparse video.
    // Raise the parity floor without counting another loss sample.
    if (burst) {
      fec = std::max(fec, 30);
      wide_clean = clean = 0;
      if (fec == 30) lighter = 0;
    }
    if (report <= last || !fresh(now, report)) return result;
    congested = pending_congestion;
    pending_congestion = false;
    const auto gap = report - last;
    if (gap > 850ms) reset_evidence();
    last = report;
    if (missing > expected) {
      reset_evidence();
      return result;
    }

    // Negative evidence is actionable immediately. Upward probes require
    // both headroom and an unbroken run of usable, timely observations.
    const bool have_rf = rssi != unknown || snr != unknown;
    const bool falling = weaker(rssi, history.latest().rssi) ||
                         weaker(snr, history.latest().snr);
    const bool complete = (rssi != unknown || history.latest().rssi == unknown) &&
                          (snr != unknown || history.latest().snr == unknown);
    history.add({report, rssi, snr});
    const int limit = ceiling(rssi, snr, width == 40 ? 3 : 0);
    const int promote = recovery_ceiling(rssi, snr, width == 40 ? 6 : 3);
    const bool weak = result.mcs > limit || (width == 40 && limit < 2);

    // Pool short windows rather than ignoring loss on sparse video. A
    // solitary lost packet with no traffic must not look like a 100% fade.
    sparse_total += expected;
    sparse_missing += missing;
    const bool sparse = sparse_total < 20;
    if (sparse && ++sparse_reports < 4) {
      clean = wide_clean = lighter = 0;
      if (sparse_missing >= 2) fec = std::max(fec, 30);
      if (!weak) return result;
    }
    const bool enough = sparse_total >= 20 || sparse_missing >= 3;
    const auto loss = enough ? sparse_missing * 1000 / sparse_total : 0;
    const bool low_loss = !sparse && sparse_missing * 200 <= sparse_total;
    sparse_total = sparse_missing = sparse_reports = 0;

    // A weak reverse path may deliver good-looking but very rare reports.
    // Avoid counting copies of one report as a healthy return channel.
    const bool usable = complete && have_rf && !sparse && gap >= 100ms &&
                        !history.starved() && !history.fading();
    const int needed = (loss >= 80 || limit == 0) ? 40
                       : (weak || burst || loss >= 30) ? 30
                       : (!low_loss || limit <= 1) ? 20 : 10;
    const bool declining = falling || history.drifting();
    protect(needed, usable && !congested, declining);

    // Two bad windows out of three catch interrupted loss. Do not trade
    // away radio capacity just because the local encoder queue filled.
    const bool bad = loss >= 40;
    const bool repeated = bad && recent_bad != 0;
    recent_bad = ((recent_bad << 1) | int(bad)) & 3;
    // At the range edge react to sustained moderate loss too. With
    // plenty of RF headroom let parity deal with isolated interference.
    const bool marginal = loss >= 20 && have_rf && promote <= result.mcs;
    moderate = marginal ? std::min(moderate + 1, 5) : 0;
    const bool severe = loss >= 120;
    const bool good = usable && low_loss && !congested && !burst;
    const bool can_widen = width == 20 && wide && result.mcs >= 2 &&
                           rssi != unknown && snr != unknown &&
                           ceiling(rssi, snr, 6) >= result.mcs;
    clean = good && promote > result.mcs ? std::min(clean + 1, votes) : 0;
    wide_clean = good && can_widen ? std::min(wide_clean + 1, votes) : 0;

    if (!weak && !severe && now < settle) return result;
    if (weak || severe || repeated || moderate >= 5) {
      const int drop = severe ? 2 : (repeated || moderate >= 5) ? 1 : 0;
      result.mcs = std::clamp(result.mcs - drop, 0, limit);
      if (result.mcs < current && current <= 5)
        retry[width == 40][current].failed(now, 5s, 20s);
      if (width == 40 && result.mcs <= 2) {
        result.width = 20;
        width_retry.failed(now, 15s, 60s);
        widen_after = width_retry.until;
      }
    } else if (!declining && history.ready()) {
      // Only probe the wider channel at the current MCS. The retune can
      // still fail or be refused. Do not penalize the working narrow link.
      const bool retrying = widen_after != Clock::time_point{};
      if (wide_clean == votes && now >= widen_after &&
          (retrying || result.mcs == 5) && now >= retry[1][result.mcs].until) {
        result.width = 40;
      } else if (clean == votes && result.mcs < 5 &&
                 now >= retry[width == 40][result.mcs + 1].until) {
        ++result.mcs;
      }
    }
    if (result.width != width || result.mcs != current) {
      clean = wide_clean = recent_bad = moderate = 0;
      settle = now + (result.width != width ? 1s : 400ms);
    }
    return result;
  }

 private:
  static constexpr int unknown = -128;
  static constexpr int votes = 15;

  static bool weaker(int value, int previous) {
    return value != unknown && previous != unknown && value < previous;
  }

  static int recovery_ceiling(int rssi, int snr, int margin) {
    // A missing metric cannot unlock high rates after noise or a fade.
    const int top = (rssi == unknown || snr == unknown) ? 2 : 5;
    return std::min(top, ceiling(rssi, snr, margin));
  }

  struct Observation {
    Clock::time_point time{};
    int rssi = unknown, snr = unknown;
  };

  struct History {
    // At 5 Hz each third spans 3 s. A slow 0.5 dB/s fade separates
    // the outer means by 3 dB, even when individual readings vary.
    static constexpr int capacity = 3 * votes;
    std::array<Observation, capacity> samples{};
    int count = 0;

    const Observation& latest() const { return samples.back(); }
    void add(Observation sample) {
      std::move(samples.begin() + 1, samples.end(), samples.begin());
      samples.back() = sample;
      count = std::min(count + 1, capacity);
    }
    bool starved() const {
      using namespace std::chrono_literals;
      const int n = std::min(count, votes);
      return n >= 5 && latest().time - samples[capacity - n].time > (n - 1) * 350ms;
    }
    bool ready() const {
      using namespace std::chrono_literals;
      if (count < votes || latest().time - samples[capacity - votes].time < 2500ms)
        return false;
      // When the link is already changing at startup, collect the full
      // trend window before trusting a short plateau between 1 dB steps.
      if (count < capacity) {
        for (int i = capacity - count; i < capacity; ++i) {
          if (samples[i].rssi != latest().rssi || samples[i].snr != latest().snr)
            return false;
        }
      }
      return true;
    }
    // Compare the first and last thirds of a window. Skip unmatched RF
    // values (e.g. a report sharing its sequence word with a real NACK).
    bool declining(int Observation::*metric, int length, int half_db) const {
      if (count < length) return false;
      const int n = length / 3;
      int delta = 0, pairs = 0;
      for (int i = 0; i < n; ++i) {
        const int before = samples[capacity - length + i].*metric;
        const int after = samples[capacity - n + i].*metric;
        if (before == unknown || after == unknown) continue;
        delta += before - after;
        ++pairs;
      }
      return 2 * pairs >= n && 2 * delta >= half_db * pairs;
    }
    // A 2 dB fade resets the clean run. A slower 0.5 dB decline over
    // the longer window only vetoes an upward step or a reduction in FEC.
    bool fading() const {
      return declining(&Observation::rssi, votes, 4) ||
             declining(&Observation::snr, votes, 4);
    }
    bool drifting() const {
      return declining(&Observation::rssi, capacity, 1) ||
             declining(&Observation::snr, capacity, 1);
    }
  } history;

  void reset_evidence() {
    history = {};
    clean = wide_clean = recent_bad = moderate = lighter = 0;
    sparse_total = sparse_missing = sparse_reports = 0;
  }

  void protect(int needed, bool usable, bool falling) {
    if (needed >= fec) {
      fec = needed;
      lighter = 0;
    } else if (!usable) {
      lighter = 0;
    } else if (++lighter >= 10 && !falling) {
      fec -= 10;
      lighter = 0;
    }
  }

  Clock::time_point queue_settle{}, count_until{}, recover_after{};
  int queue_drops = 0, queue_cap = 0, recovery_target = 0;
  struct RetryGate {
    Clock::time_point until{};
    std::chrono::seconds delay{};
    void failed(Clock::time_point now, std::chrono::seconds initial,
                std::chrono::seconds maximum) {
      using namespace std::chrono_literals;
      delay = delay.count() && now < until + 15s
                  ? std::min(delay * 2, maximum) : initial;
      until = now + delay;
    }
  };
  std::array<std::array<RetryGate, 6>, 2> retry{};
  RetryGate width_retry{};
  Clock::time_point last{}, settle{}, widen_after{}, narrow_retry{};
  bool engaged = false;
  uint64_t sparse_total = 0, sparse_missing = 0;
  unsigned sparse_reports = 0;
  bool pending_congestion = false;
  int clean = 0, wide_clean = 0, recent_bad = 0, moderate = 0;
  int fec = 20, lighter = 0;
};
}  // namespace openhd::wb
