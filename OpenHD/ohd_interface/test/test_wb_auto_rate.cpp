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
    if (link.radio.mcs != (i < 15 ? 0 : 1) || link.radio.width != 20) return false;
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
}  // namespace

int main() {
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
  // At the 2 Mbit/s floor, a queue drop must not leave a stale cap.
  AutoRate floor_rate;
  floor_rate.observe_queue(now, 2, 2000);
  if (floor_rate.limit_video(24000) != 24000) return 40;
  floor_rate.observe_queue(now + 3s, 2, 2100);
  if (floor_rate.limit_video(24000) != 2000) return 41;

  AutoRate queue;
  queue.observe_queue(now, 1, 25000);
  if (queue.limit_video(34545) != 34545) return 22;
  queue.observe_queue(now + 4s, 1, 25000);  // isolated drop
  if (queue.limit_video(34545) != 34545) return 23;
  queue.observe_queue(now + 5s, 1, 25000);
  queue.observe_queue(now + 6s, 3, 25000);  // settling
  if (queue.limit_video(34545) != 22500) return 24;
  queue.observe_queue(now + 15s, 0, 22500);
  if (queue.limit_video(34545) != 22500) return 25;
  queue.observe_queue(now + 16s, 0, 22500);
  if (queue.limit_video(34545) != 23500) return 26;
  if (queue.limit_video(16000) != 16000) return 27;
  queue = {};
  if (queue.limit_video(34545) != 34545) return 28;
  // A brief radio downgrade must not erase the sender's queue backoff.
  AutoRate dip;
  dip.observe_queue(now, 2, 25000);
  if (dip.limit_video(16000) != 16000 || dip.limit_video(34545) != 22500)
    return 32;
  dip.observe_queue(now + 10s, 0, 22500);
  if (dip.limit_video(34545) != 23500) return 33;
  dip.observe_queue(now + 15s, 0, 23500);
  dip.observe_queue(now + 20s, 0, 24500);
  if (dip.limit_video(34545) != 25500) return 34;
  for (int i = 1; i <= 10; ++i)
    dip.observe_queue(now + 20s + i * 5s, 0, 25500);
  if (dip.limit_video(40000) != 40000) return 40;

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
