#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cstdint>

#include "wb_video_queue.h"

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
  // Wire values for Smart Link v1 in the Air FEC performance message.
  enum class Status { Tracking = 1, Fallback, MissingRF, Loss, Signal, Recovery };
  Status status() const { return state; }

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
    queue.pause();
    state = Status::Fallback;
    fec = 40;
    widen_after = std::max(width_retry.until, now + std::chrono::seconds(8));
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

  VideoQueueController queue;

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
      state = Status::Loss;
      fec = std::max(fec, 30);
      clear_votes();
      if (fec == 30) lighter = 0;
    }
    if (report <= last || !fresh(now, report)) return result;
    congested = pending_congestion;
    pending_congestion = false;
    if (width != last_width) {
      // Retunes are asynchronous. Require fresh evidence at the new width.
      clear_votes();
      last_width = width;
    }
    const auto gap = report - last;
    if (gap > 850ms) reset_evidence();
    last = report;
    if (missing > expected) {
      reset_evidence();
      return result;
    }

    // A single bad RF reading can be an antenna null. Only defer it
    // when the two preceding reports support this profile and the packet
    // stream is healthy. A second dip, real loss or a joint fade wins.
    const bool have_rf = rssi != unknown || snr != unknown;
    const bool falling = weaker(rssi, history.latest().rssi) ||
                         weaker(snr, history.latest().snr);
    const bool complete = (rssi != unknown || history.latest().rssi == unknown) &&
                          (snr != unknown || history.latest().snr == unknown);
    const int margin = width == 40 ? 3 : 0;
    const int limit = ceiling(rssi, snr, margin);
    const int promote = recovery_ceiling(rssi, snr, width == 40 ? 6 : 3);
    const int required = std::max(result.mcs, width == 40 ? 2 : 0);
    const bool below = limit < required;
    const bool isolated = below && !burst && !congested && missing == 0 &&
        expected >= 20 && gap <= 350ms && now >= settle &&
        rssi != unknown && snr != unknown &&
        (ceiling(rssi, unknown, margin) >= required ||
         ceiling(unknown, snr, margin) >= required) &&
        history.supported(required, margin);
    const bool weak = below && !isolated;
    state = burst ? Status::Loss
            : rssi == unknown || snr == unknown ? Status::MissingRF
            : below || (result.mcs < 5 && promote <= result.mcs) ? Status::Signal
            : result.mcs < 5 ? Status::Recovery : Status::Tracking;
    history.add({report, rssi, snr, expected, missing});
    if (result.mcs <= 1) rebuilding = true;

    // Pool short windows rather than ignoring loss on sparse video. A
    // solitary lost packet with no traffic must not look like a 100% fade.
    sparse_total += expected;
    sparse_missing += missing;
    const bool sparse = sparse_total < 20;
    if (sparse && ++sparse_reports < 4) {
      clear_votes();
      lighter = 0;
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
                       : (below || burst || loss >= 30) ? 30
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
    if (!low_loss && !sparse) state = Status::Loss;
    // A missing RF sample or one slightly lossy window costs a vote.
    // Loss bursts, an overloaded sender and sparse feedback invalidate
    // earlier evidence. Never promote on the bad sample itself.
    const bool good = usable && low_loss && !congested && !burst && !below;
    const bool can_widen = width == 20 && wide && result.mcs >= 2 &&
                           rssi != unknown && snr != unknown &&
                           ceiling(rssi, snr, 6) >= result.mcs;
    if (bad || congested || burst || below || sparse || history.starved()) {
      clear_votes();
    } else {
      clean.add(good && promote > result.mcs);
      const bool measured = good && rssi != unknown && snr != unknown;
      // Remember only a sustained, healthy rate. A brief probe never
      // qualifies as a known working profile.
      stable.add(measured && limit >= result.mcs);
      if (stable.passes(10) && result.mcs >= 2 && history.low_loss(10)) {
        proven = result;
        proven_until = now + 15s;
      }
      strong.add(measured && missing == 0 && now - report <= 250ms &&
                 ceiling(rssi, snr, margin + 6) > result.mcs);
      if (can_widen) wide_clean.add(good);
      else wide_clean = {};
    }

    if (!weak && !severe && now < settle) return result;
    if (weak || severe || repeated || moderate >= 5) {
      const int drop = severe ? 2 : (repeated || moderate >= 5) ? 1 : 0;
      result.mcs = std::clamp(result.mcs - drop, 0, limit);
      if (result.mcs < current && current <= 5) {
        // Once at the floor, old high readings describe a different link.
        // Rebuild the trend from the new floor, keeping failed-rate timers.
        if (result.mcs == 0) history = {};
        rebuilding = true;
        retry[width == 40][current].failed(now, 5s, 20s);
      }
      if (width == 40 && result.mcs <= 2) {
        result.width = 20;
        width_retry.failed(now, 15s, 60s);
        widen_after = width_retry.until;
      }
    } else if (good && !history.drifting()) {
      // Three independent, lossless reports can restore a recently
      // proven rate. Changes of width stay on the longer window.
      const bool ready = !falling && history.ready() && history.low_loss(votes);
      const bool fast = rebuilding && strong.passes(quick_votes) &&
                        history.quick_ready();
      // Only probe the wider channel at the current MCS. The retune can
      // still fail or be refused. Do not penalize the working narrow link.
      const bool retrying = widen_after != Clock::time_point{};
      if (ready && wide_clean.passes(13) && now >= widen_after &&
          (retrying || result.mcs == 5) && now >= retry[1][result.mcs].until) {
        result.width = 40;
      } else if (result.mcs < 5 && (fast || (ready && clean.passes(12))) &&
                 now >= retry[width == 40][result.mcs + 1].until) {
        ++result.mcs;
        if (fast && now < proven_until && width <= proven.width) {
          // Leave one step in reserve and never skip a failed probe.
          const int top = std::min(proven.mcs - 1, history.quick_limit(margin + 9));
          while (result.mcs < top &&
                 now >= retry[width == 40][result.mcs + 1].until)
            ++result.mcs;
          proven_until = {};  // At most one jump per proven profile.
        }
        if (result.mcs == 5) rebuilding = false;
      }
    }
    if (result.width != width || result.mcs != current) {
      clear_votes();
      recent_bad = moderate = 0;
      settle = now + (result.width > width ? 1s : 400ms);
    }
    return result;
  }

 private:
  static constexpr int unknown = -128;
  static constexpr int votes = 15;
  static constexpr int quick_votes = 3;

  template <int N>
  struct Window {
    std::bitset<N> good;
    int count = 0;
    void add(bool vote) {
      good <<= 1;
      good.set(0, vote);
      count = std::min(count + 1, N);
    }
    bool passes(unsigned needed) const {
      return count == N && good[0] && good[1] && good.count() >= needed;
    }
  };
  void clear_votes() {
    clean = wide_clean = {};
    strong = {};
    stable = {};
  }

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
    uint32_t expected = 0, missing = 0;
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
    // Weight losses by traffic. A low-volume report can miss a packet
    // without invalidating the entire run. Keep the aggregate <= 0.5%.
    bool low_loss(int n) const {
      uint64_t expected = 0, missing = 0;
      for (int i = capacity - n; i < capacity; ++i) {
        expected += samples[i].expected;
        missing += samples[i].missing;
      }
      return expected > 0 && missing * 200 <= expected;
    }
    bool supported(int mcs, int margin) const {
      using namespace std::chrono_literals;
      if (count < 2 || latest().time - samples[capacity - 2].time > 350ms)
        return false;
      for (int i = capacity - 2; i < capacity; ++i) {
        const auto& s = samples[i];
        if (s.rssi == unknown || s.snr == unknown ||
            ceiling(s.rssi, s.snr, margin) < mcs) return false;
      }
      return true;
    }
    bool quick_ready() const {
      using namespace std::chrono_literals;
      if (count < quick_votes) return false;
      for (int i = capacity - quick_votes + 1; i < capacity; ++i) {
        const auto gap = samples[i].time - samples[i - 1].time;
        if (gap < 140ms || gap > 325ms) return false;
      }
      // Tolerate a 1 dB oscillation, including RSSI and SNR jitter in
      // opposite directions. Reject a real decline or a last-sample dip.
      for (int i = capacity - quick_votes; i < capacity - 1; ++i) {
        if (samples[i].rssi > latest().rssi + 1 ||
            samples[i].snr > latest().snr + 1) return false;
      }
      return true;
    }
    int quick_limit(int margin) const {
      int limit = 5;
      for (int i = capacity - quick_votes; i < capacity; ++i)
        limit = std::min(limit, ceiling(samples[i].rssi, samples[i].snr, margin));
      return limit;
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
    clear_votes();
    recent_bad = moderate = lighter = 0;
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
  Status state = Status::Tracking;
  bool engaged = false;
  uint64_t sparse_total = 0, sparse_missing = 0;
  unsigned sparse_reports = 0;
  bool pending_congestion = false;
  bool rebuilding = false;
  Window<votes> clean{}, wide_clean{};
  Window<quick_votes> strong{};
  Window<10> stable{};
  Target proven{0, 20};
  Clock::time_point proven_until{};
  int last_width = 0;
  int recent_bad = 0, moderate = 0;
  int fec = 20, lighter = 0;
};
}  // namespace openhd::wb
