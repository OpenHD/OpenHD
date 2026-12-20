#include "../inc/wb_auto_rate.h"
#include "../inc/wb_link_rate_budget.h"

#include <iostream>

int main() {
  using namespace openhd::wb;
  using namespace std::chrono_literals;
  AutoRate control;
  auto now = AutoRate::Clock::time_point{} + 1min;
  AutoRate::Target radio{2, 20};
  auto sample = [&](int missing, bool wide = true, bool busy = false) {
    now += 200ms;
    radio = control.update(now, now, 200, missing, radio.mcs, radio.width,
                           wide, busy);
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
    radio = control.update(now, now, 200, 0, radio.mcs, radio.width, true, false);
  if (radio.mcs != 2) return 2;
  sample(0);
  if (radio.mcs != 3 || budget() != 12825) return 3;
  for (int i = 0; i < 30; ++i) sample(0, true, true);
  if (radio.mcs != 3) return 4;
  for (int i = 0; i < 60; ++i) sample(0, false);
  if (radio.mcs != 5 || radio.width != 20 || budget() != 18208) return 5;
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
  if (radio.width != 40 || radio.mcs != 2 || budget() != 16308) return 20;
  AutoRate veto;
  for (int i = 0; i < 14; ++i) {
    now += 200ms;
    veto.update(now, now, 200, 0, 2, 40, true, false);
  }
  veto.update(now + 100ms, now, 200, 0, 2, 40, true, true);
  now += 200ms;
  if (veto.update(now, now, 200, 0, 2, 40, true, false).mcs != 2) return 21;
  if (AutoRate::fresh(now, now - 1500ms) || !AutoRate::fresh(now, now - 1499ms))
    return 11;
  // Check parity and the resulting camera budget at fixed MCS 5 / 40 MHz.
  AutoRate parity;
  auto loss = [&](int missing, int count) {
    for (int i = 0; i < count; ++i) {
      now += 200ms;
      parity.update(now, now, 200, missing, 5, 40, true, false);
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
                            selected.width, true, false);
  }
  if (selected.mcs != 5 || selected.width != 40) return 17;
  AutoRate marginal;
  for (int wait : {25, 50, 100}) {
    now += 500ms;
    marginal.update(now, now, 100, 5, 4, 20, false, false);
    now += 200ms;
    if (marginal.update(now, now, 100, 5, 4, 20, false, false).mcs != 3)
      return 18;
    for (int tick = 1; tick <= wait; ++tick) {
      now += 200ms;
      if (marginal.update(now, now, 100, 0, 3, 20, false, false).mcs !=
          (tick == wait ? 4 : 3)) return 19;
    }
  }
  AutoRate bursts;
  for (int tick = 0; tick < 16; ++tick) {
    now += 200ms;
    if (bursts.update(now, now, 400, 1, 3, 40, true, false, true).mcs != 3)
      return 29;
  }
  if (bursts.fec_percent() != 30) return 30;
  for (int tick = 0; tick < 10; ++tick) {
    now += 200ms;
    bursts.update(now, now, 400, 0, 3, 40, true, false);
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
    if (boundary.update(now, now, 199, 1, 2, 20, false, false).mcs != 2)
      return 35;
  }
  if (boundary.fec_percent() != 20) return 36;

  // NACKs arrive independently of the 200 ms quality report.
  AutoRate between;
  between.update(now, now, 200, 0, 2, 20, false, false);
  between.update(now + 100ms, now, 200, 0, 2, 20, false, false, true);
  if (between.fec_percent() != 30) return 37;
  between.update(now + 200ms, now + 200ms, 10, 0, 2, 20, false, false, true);
  if (between.fec_percent() != 30) return 38;
  between.update(now + 400ms, now + 400ms, 200, 20, 2, 20, false, false);
  between.update(now + 500ms, now + 400ms, 200, 20, 2, 20, false, false, true);
  if (between.fec_percent() != 40) return 39;
  return 0;
}
