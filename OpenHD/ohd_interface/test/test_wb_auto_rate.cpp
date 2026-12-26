#include "../inc/wb_auto_rate.h"
#include "../inc/wb_link_rate_budget.h"

#include <iostream>

namespace {
using openhd::wb::AutoRate;
using namespace std::chrono_literals;
using Mode = AutoRate::Mode;
constexpr int unknown = -128;

// Feed the selected profile into the next observation, as the Air worker does.
struct Link {
  AutoRate control;
  AutoRate::Target radio;
  AutoRate::Clock::time_point now{1min};

  explicit Link(int mcs, int width = 20) : radio{mcs, width} {}

  void report(int rssi, int snr, unsigned lost = 0, unsigned expected = 200,
              std::chrono::milliseconds interval = 200ms) {
    now += interval;
    radio = control.update(now, now, expected, lost, radio.mcs, radio.width,
                           true, false, false, rssi, snr);
  }
};

bool test_fade() {
  // A step every two seconds looks stationary to a short-term controller.
  for (int ms_per_db : {500, 2000}) {
    for (bool fade_rssi : {true, false}) {
      Link link(2);
      for (int tick = 0; tick < 40 * ms_per_db / 200; ++tick) {
        const auto previous = link.radio;
        const int drop = tick * 200 / ms_per_db;
        link.report(fade_rssi ? -55 - drop : -55, fade_rssi ? 33 : 33 - drop);
        if (link.radio.mcs > previous.mcs || link.radio.width != 20) return false;
      }
      if (link.radio.mcs != 0 || link.control.fec_percent() != 40) return false;
    }
  }
  Link edge(2);
  for (int i = 0; i < 14; ++i) edge.report(-55, 33);
  edge.report(-57, 33);
  return edge.radio.mcs == 2;  // Fade on the deciding sample.
}

bool test_noisy_range_edge() {
  // Only one measurement is deteriorating. Add independent +/-2 dB
  // fluctuations to both, with a reproducible sequence on every platform.
  for (uint32_t seed = 1; seed <= 32; ++seed) {
    for (bool fade_rssi : {true, false}) {
      uint32_t state = seed;
      auto jitter = [&] {
        state = 1664525u * state + 1013904223u;
        return int((state >> 16) % 5) - 2;
      };
      Link link(2);
      for (int tick = 0; tick < 300; ++tick) {
        const int before = link.radio.mcs;
        const int drop = tick / 10;
        const int rssi = -55 - (fade_rssi ? drop : 0) + jitter();
        const int snr = 33 - (fade_rssi ? 0 : drop) + jitter();
        link.report(rssi, snr);
        if (link.radio.mcs > before || link.radio.width != 20) return false;
      }
    }
  }
  return true;
}

bool test_recovery() {
  Link link(0);
  // A stationary receiver with +/-1 dB jitter must escape fallback.
  for (int i = 0; i < 300; ++i) {
    const int n = (i * 2 / 5) % 3;
    link.report(-56 + n, 32 + (n + 1) % 3);
  }
  if (link.radio.mcs != 5 || link.radio.width != 40) return false;

  Link sparse_return(2);
  // Every fourth report arrives. None is stale, but the return path is weak.
  for (int i = 0; i < 75; ++i) sparse_return.report(-55, 33, 0, 200, 800ms);
  if (sparse_return.radio.mcs > 2 || sparse_return.radio.width != 20) return false;
  Link no_rf(0);
  for (int i = 0; i < 75; ++i) no_rf.report(unknown, unknown);
  if (no_rf.radio.mcs != 0) return false;

  // After a fade, losing either metric must not unlock faster profiles.
  for (bool rssi_only : {true, false}) {
    Link partial(5, 40);
    partial.report(rssi_only ? -55 : -90, rssi_only ? 4 : 33);
    if (partial.radio.mcs != 0 || partial.radio.width != 20) return false;
    for (int i = 0; i < 160; ++i) {
      partial.report(rssi_only ? -55 : unknown, rssi_only ? unknown : 33);
      if (partial.radio.mcs > 2 || partial.radio.width != 20) return false;
    }
  }
  return true;
}

bool test_feedback_timeout() {
  Link link(5, 40);
  auto& control = link.control;
  const auto last = link.now;
  if (control.mode(last, {}, true, false) != Mode::Manual) return false;
  if (control.mode(last + 1499ms, last, true, false) != Mode::Tracking)
    return false;
  for (auto age : {1500ms, 8000ms}) {
    link.now = last + age;
    if (control.mode(link.now, last, true, false) != Mode::Fallback ||
        control.fec_percent() != 40) return false;
  }
  link.radio = AutoRate::fallback;
  if (link.radio.mcs != 0 || link.radio.width != 20) return false;
  for (int i = 1; i <= 15; ++i) {
    const auto next = link.now + 200ms;
    if (control.mode(next, next, true, false) != Mode::Tracking) return false;
    link.report(-55, 33);
    if (link.radio.mcs != std::min(i / 3, 5) || link.radio.width != 20) return false;
  }
  // An explicit opt-out or a higher priority control source releases the link.
  if (control.mode(link.now, link.now, true, true) != Mode::Manual ||
      control.mode(link.now + 2s, link.now, true, false) != Mode::Manual)
    return false;
  link.now += 3s;
  return control.mode(link.now, link.now, true, false) == Mode::Tracking &&
         control.mode(link.now, link.now, false, false) == Mode::Manual;
}

bool test_loss_windows() {
  Link sparse(3, 40);
  sparse.report(-55, 33, 1, 1);
  if (sparse.radio.mcs != 3) return false;
  for (int i = 0; i < 10; ++i) sparse.report(-55, 33, 3, 10);
  if (sparse.radio.mcs >= 3 || sparse.control.fec_percent() != 40) return false;

  Link interrupted(3);
  for (int lost : {8, 0, 8}) interrupted.report(-55, 33, lost);
  if (interrupted.radio.mcs != 2) return false;
  Link edge(2), strong(2);
  for (int i = 0; i < 5; ++i) {
    edge.report(-77, 14, 4);
    strong.report(-55, 33, 4);
  }
  return edge.radio.mcs == 1 && strong.radio.mcs == 2;
}

bool test_width_retries() {
  // A failed probe needs an immediate downshift. If the worker misses
  // it, keep the request alive even if the next report is clean.
  AutoRate worker;
  const auto t = AutoRate::Clock::time_point{} + 1min;
  if (worker.requested_width(t, 20, 40) != 40 ||
      worker.requested_width(t + 200ms, 40, 20) != 20 ||
      worker.requested_width(t + 400ms, 40, 20) != 40 ||
      worker.requested_width(t + 2200ms, 40, 40) != 20 ||
      worker.requested_width(t + 2400ms, 20, 20) != 20 ||
      worker.requested_width(t + 10s, 40, 40) != 40) return false;

  // The margin for 20 MHz MCS 5 is insufficient for the wider profile.
  Link marginal(5);
  for (int i = 0; i < 30; ++i) marginal.report(-60, 28);
  if (marginal.radio.mcs != 5 || marginal.radio.width != 20) return false;
  for (int i = 0; i < 14; ++i) marginal.report(-55, 33);
  if (marginal.radio.width != 20) return false;
  marginal.report(-55, 33);
  if (marginal.radio.mcs != 5 || marginal.radio.width != 40) return false;

  Link link(2, 40);
  // The narrow link sustains MCS 2 but the wider channel repeatedly fails.
  for (int seconds : {15, 30, 60}) {
    link.report(-80, 8);
    if (link.radio.width != 20) return false;
    for (int i = 1; i <= seconds * 5; ++i) {
      link.report(-73, 18);
      if (link.radio.width != (i == seconds * 5 ? 40 : 20)) return false;
    }
    if (link.radio.mcs != 2) return false;
  }
  return true;
}
bool test_return_to_range() {
  Link link(5, 40);
  for (int i = 0; i < 12; ++i) link.report(-51, 36);
  link.report(-91, 4, 28);
  if (link.radio.mcs != 0 || link.radio.width != 20) return false;
  for (int i = 1; i <= 3; ++i) {
    link.report(-51, 36);
    if (link.radio.mcs != (i == 3 ? 4 : 0) || link.radio.width != 20)
      return false;
  }
  // An unsuccessful jump cannot repeat on the same evidence.
  link.report(-90, 4, 28);
  for (int i = 0; i < 3; ++i) link.report(-51, 36);
  if (link.radio.mcs != 1) return false;

  Link expired(5, 40);
  for (int i = 0; i < 12; ++i) expired.report(-51, 36);
  expired.report(-91, 4);
  expired.now += 16s;
  for (int i = 0; i < 3; ++i) expired.report(-51, 36);
  if (expired.radio.mcs != 1) return false;

  // A 1% spike every two seconds used to erase the entire clean run.
  Link loiter(0);
  uint32_t seed = 1777;
  auto jitter = [&] {
    seed = 1664525u * seed + 1013904223u;
    return int((seed >> 16) % 5) - 2;
  };
  for (int i = 1; i <= 100; ++i) {
    const int rssi = -53 + jitter();
    loiter.report(rssi, 34 + jitter(), i % 10 == 0 ? 2 : 0);
  }
  if (loiter.radio.mcs < 4) return false;
  // RSSI and SNR can move in opposite directions on every report.
  Link alternating(0);
  for (int i = 0; i < 50; ++i)
    alternating.report(-51 + i % 2, 36 - i % 2);
  if (alternating.radio.mcs < 4) return false;
  // A return with no new RF data cannot use the saved rate.
  Link missing(5, 40);
  for (int i = 0; i < 12; ++i) missing.report(-51, 36);
  missing.report(-91, 4);
  for (int i = 0; i < 12; ++i) missing.report(-51, unknown);
  if (missing.radio.mcs != 0) return false;
  Link rolling(2);
  for (int i = 1; i <= 15; ++i) rolling.report(-55, 33, i % 6 == 0 ? 2 : 0);
  if (rolling.radio.mcs != 3) return false;
  Link over(2);
  for (int i = 1; i <= 60; ++i) over.report(-55, 33, i % 6 == 0 ? 6 : 1);
  return over.radio.mcs == 2;
}

bool test_outliers() {
  for (bool power : {true, false}) {
    Link link(5, 40);
    for (int i = 0; i < 10; ++i) link.report(-51, 36);
    const int rssi = power ? -91 : -51;
    const int snr = power ? 36 : 4;
    link.report(rssi, snr);
    if (link.radio.mcs != 5 || link.control.fec_percent() != 40) return false;
    link.report(-51, 36);
    if (link.radio.mcs != 5) return false;
    link.report(-51, 36);
    link.report(rssi, snr);
    link.report(rssi, snr);
    if (link.radio.mcs != 0 || link.radio.width != 20) return false;
    Link loss(5, 40);
    for (int i = 0; i < 10; ++i) loss.report(-51, 36);
    loss.report(rssi, snr, 1);
    if (loss.radio.mcs != 0) return false;
  }
  for (const auto gap : {50ms, 400ms, 800ms}) {
    Link slow(0);
    for (int i = 0; i < 10; ++i) slow.report(-51, 36, 0, 200, gap);
    if (slow.radio.mcs != 0) return false;
  }
  return true;
}

bool test_queue() {
  using namespace openhd::wb;
  QueueMeter meter;
  for (int depth : {0, 1, 0, 2}) meter.record(depth);
  const auto samples = meter.take();
  if (samples.pictures != 4 || samples.depth_sum != 3 || meter.take().pictures)
    return false;
  const auto t = AutoRate::Clock::time_point{} + 60s;
  VideoQueueController q;
  q.observe(t, 2, 2000, {}, true);
  if (q.limit(24000) != 24000) return false;
  q.observe(t + 3s, 2, 2100, {}, true);
  if (q.limit(24000) != 2000) return false;
  q = {};
  q.observe(t, 1, 25000, {}, true);
  q.observe(t + 4s, 1, 25000, {}, true);
  if (q.limit(34545) != 34545) return false;
  q.observe(t + 5s, 1, 25000, {}, true);
  q.observe(t + 5200ms, 3, 25000, {}, true);
  if (q.limit(16000) != 16000 || q.limit(34545) != 22500) return false;
  // No phantom recovery from stale feedback, idle video or a worker stall.
  for (int i = 1; i <= 12; ++i)
    q.observe(t + 5200ms + i * 200ms, 0, 22500, {6, 0}, false);
  q.observe(t + 10s, 0, 22500, {}, true);
  if (q.limit(34545) != 22500) return false;
  q = {};
  q.observe(t, 2, 8000, {}, true);
  if (q.limit(24000) != 7200) return false;
  int previous = 7200;
  for (int i = 1; i <= 35; ++i) {
    q.observe(t + i * 200ms, 0, previous, {6, 0}, true);
    const int rate = q.limit(24000);
    if (rate < previous || rate > previous * 1.12 + 1) return false;
    if (i < 3 && rate != 7200) return false;
    if (i == 3 && rate <= 7200) return false;
    previous = rate;
  }
  if (q.limit(40000) != 40000) return false;
  // An isolated keyframe does not lower the rate. Two busy windows do.
  q = {};
  q.observe(t, 0, 18000, {3, 0}, true);
  q.observe(t + 200ms, 0, 18000, {6, 6}, true);
  if (q.limit(24000) != 24000) return false;
  q.observe(t + 400ms, 0, 18000, {6, 6}, true);
  if (!q.congested() || q.limit(24000) >= 18000) return false;
  for (int i = 3; i <= 100; ++i)
    q.observe(t + i * 200ms, 0, q.limit(24000), {6, 12}, true);
  if (q.limit(24000) != 2000) return false;
  for (int i = 101; i <= 200; ++i)
    q.observe(t + i * 200ms, 0, q.limit(24000), {6, 0}, true);
  return q.limit(24000) == 24000;
}

}  // namespace

int main() {
  if (!test_queue()) return 49;
  if (!test_outliers()) return 50;
  if (!test_return_to_range()) return 51;
  if (!test_fade()) return 43;
  if (!test_recovery()) return 44;
  if (!test_feedback_timeout()) return 45;
  if (!test_loss_windows()) return 46;
  if (!test_width_retries()) return 47;
  if (!test_noisy_range_edge()) return 48;
  using namespace openhd::wb;
  using namespace std::chrono_literals;
  AutoRate control;
  auto now = AutoRate::Clock::time_point{} + 1min;
  AutoRate::Target radio{2, 20};
  auto sample = [&](int missing, bool wide = true, bool busy = false) {
    now += 200ms;
    radio = control.update(now, now, 200, missing, radio.mcs, radio.width,
                           wide, busy, false, -55, 32);
  };
  auto budget = [&] {
    const auto rate = rtl8812au_get_max_rate_5G_kbits(radio.mcs, radio.width);
    const int video = wifi_video_budget_kbits(
        AutoRate::video_budget(rate, true), 20, radio.width, radio.mcs);
    std::cout << radio.width << " MHz MCS " << radio.mcs << " -> " << video
              << " kbit/s" << std::endl;
    return video;
  };
  if (budget() != 10450 || AutoRate::video_budget(13200, false) != 13200) return 1;
  for (int i = 0; i < 14; ++i) sample(1);
  for (int i = 0; i < 30; ++i)
    radio = control.update(now, now, 200, 0, radio.mcs, radio.width, true, false, false, -55, 32);
  if (radio.mcs != 2) return 2;
  sample(0);
  if (radio.mcs != 3 || budget() != 12825) return 3;
  for (int i = 0; i < 30; ++i) sample(0, true, true);
  if (radio.mcs != 3) return 4;
  for (int i = 0; i < 60; ++i) sample(0, false);
  if (radio.mcs != 5 || radio.width != 20 || budget() != 18208) return 5;
  // A new 40 MHz capability requires a complete clean run.
  for (int i = 0; i < 14; ++i) sample(0);
  if (radio.width != 20) return 42;
  sample(0);
  if (radio.width != 40 || budget() != 31667) return 6;
  for (int i = 0; i < 10; ++i) sample(3);
  sample(8);
  if (radio.mcs != 5) return 7;
  sample(8);
  if (radio.mcs != 4 || budget() != 23750) return 8;
  sample(3);
  sample(24);
  if (radio.mcs != 2 || radio.width != 20 || budget() != 10450) return 9;
  for (int i = 0; i < 70; ++i) sample(0);
  if (radio.width != 20) return 10;
  for (int i = 0; i < 5; ++i) sample(0);
  // Widen in place. The narrow link has already recovered to MCS 5.
  if (radio.width != 40 || radio.mcs != 5 || budget() != 31667) return 20;
  AutoRate veto;
  for (int i = 0; i < 14; ++i) {
    now += 200ms;
    veto.update(now, now, 200, 0, 2, 40, true, false, false, -55, 32);
  }
  veto.update(now + 100ms, now, 200, 0, 2, 40, true, true, false, -55, 32);
  now += 200ms;
  if (veto.update(now, now, 200, 0, 2, 40, true, false, false, -55, 32).mcs != 2) return 21;
  if (AutoRate::fresh(now, now - 1500ms) || !AutoRate::fresh(now, now - 1499ms))
    return 11;
  // Check parity and the resulting camera budget at fixed MCS 5 / 40 MHz.
  AutoRate parity;
  auto loss = [&](int missing, int count) {
    for (int i = 0; i < count; ++i) {
      now += 200ms;
      parity.update(now, now, 200, missing, 5, 40, true, false, false, -55, 32);
    }
    const auto video = wifi_video_budget_kbits(
        AutoRate::video_budget(40000, true), parity.fec_percent(), 40, 5);
    std::cout << "FEC " << parity.fec_percent() << "% -> " << video
              << " kbit/s" << std::endl;
    return video;
  };
  if (loss(1, 9) != 31667 || loss(1, 1) != 34545) return 12;
  if (loss(2, 1) != 31667 || loss(6, 1) != 29231 || loss(16, 1) != 27143)
    return 13;
  if (loss(0, 9) != 27143) return 14;
  now += 1s;
  if (loss(0, 1) != 27143 || loss(0, 9) != 29231 ||
      loss(0, 10) != 31667 || loss(0, 10) != 34545) return 15;
  // Seven of ten periodic reports arrive. A repeated worker tick must
  // never turn a stale sample into another vote for an upward step.
  AutoRate lossy;
  auto delivered = now;
  AutoRate::Target selected{2, 20};
  for (int i = 0; i < 100; ++i) {
    now += 200ms;
    if (i % 10 < 7) delivered = now;
    if (!AutoRate::fresh(now, delivered)) return 16;
    selected = lossy.update(now, delivered, 200, 0, selected.mcs,
                            selected.width, true, false, false, -55, 32);
  }
  if (selected.mcs != 5 || selected.width != 40) return 17;
  AutoRate marginal;
  for (int wait : {25, 50, 100}) {
    now += 500ms;
    marginal.update(now, now, 100, 5, 4, 20, false, false, false, -55, 32);
    now += 200ms;
    if (marginal.update(now, now, 100, 5, 4, 20, false, false, false, -55, 32).mcs != 3)
      return 18;
    for (int tick = 1; tick <= wait; ++tick) {
      now += 200ms;
      if (marginal.update(now, now, 100, 0, 3, 20, false, false, false, -55, 32).mcs !=
          (tick == wait ? 4 : 3)) return 19;
    }
  }
  AutoRate bursts;
  for (int tick = 0; tick < 16; ++tick) {
    now += 200ms;
    if (bursts.update(now, now, 400, 1, 3, 40, true, false, true, -55, 32).mcs != 3)
      return 29;
  }
  if (bursts.fec_percent() != 30) return 30;
  for (int tick = 0; tick < 10; ++tick) {
    now += 200ms;
    bursts.update(now, now, 400, 0, 3, 40, true, false, false, -55, 32);
  }
  if (bursts.fec_percent() != 20) return 31;
  // One loss in 199 is above 0.5%, even though integer permille rounds down.
  AutoRate boundary;
  for (int i = 0; i < 15; ++i) {
    now += 200ms;
    if (boundary.update(now, now, 199, 1, 2, 20, false, false, false, -55, 32).mcs != 2)
      return 35;
  }
  if (boundary.fec_percent() != 20) return 36;

  // NACKs arrive independently of the 200 ms quality report.
  AutoRate between;
  between.update(now, now, 200, 0, 2, 20, false, false, false, -55, 32);
  between.update(now + 100ms, now, 200, 0, 2, 20, false, false, true, -55, 32);
  if (between.fec_percent() != 30) return 37;
  between.update(now + 200ms, now + 200ms, 10, 0, 2, 20, false, false, true, -55, 32);
  if (between.fec_percent() != 30) return 38;
  between.update(now + 400ms, now + 400ms, 200, 20, 2, 20, false, false, false, -55, 32);
  between.update(now + 500ms, now + 400ms, 200, 20, 2, 20, false, false, true, -55, 32);
  if (between.fec_percent() != 40) return 39;
  return 0;
}
