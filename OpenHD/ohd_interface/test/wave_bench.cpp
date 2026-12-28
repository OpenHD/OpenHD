// Synthetic IPC load and RC echo. Run with the isolated Wave lab launcher.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <vector>

#include "wave_link.h"

using Clock = std::chrono::steady_clock;
static uint64_t micros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             Clock::now().time_since_epoch())
      .count();
}
int main(int argc, char** argv) {
  if (argc != 5) return 2;
  const bool air = std::string(argv[2]) == "air";
  const unsigned fixed = std::stoul(argv[3]), seconds = std::stoul(argv[4]);
  if (fixed > 50000 || !seconds || seconds > 120) return 2;
  constexpr unsigned bytes = 1400;
  std::atomic<unsigned> received{0}, bad{0}, rate{13000};
  std::atomic<uint64_t> echo{0};
  uint64_t previous = 0;
  std::vector<uint64_t> rtt;
  unsigned sent = 0;
  {
    WaveLink link(argv[1], air);
    if (air) {
      link.register_on_receive_telemetry_data_cb([&](auto v) {
        if (v->size() != 24) {
          ++bad;
          return;
        }
        uint64_t ts;
        memcpy(&ts, v->data(), 8);
        echo = ts;
        ++received;
      });
      if (!fixed)
        link.start_smartlink(1000, 40000, [&](unsigned r) { rate = r; });
    } else {
      link.register_on_receive_video_data_cb([&](int i, auto data, int n) {
        if (i || n != bytes) {
          ++bad;
          return;
        }
        uint64_t ts;
        memcpy(&ts, data, 8);
        if (ts > previous) {
          previous = ts;
          rtt.push_back(micros() - ts);
        }
        ++received;
      });
    }
    auto v = std::make_shared<std::vector<uint8_t>>(air ? bytes : 24, 0xa5);
    openhd::FragmentedVideoFrame frame;
    frame.rtp_fragments.push_back(v);
    uint64_t start = micros() + 400000, end = start + seconds * 1000000ULL;
    uint64_t next = start, mark = start + 1000000;
    unsigned last_rx = 0, last_tx = 0;
    while (next < end) {
      std::this_thread::sleep_until(
          Clock::time_point(std::chrono::duration_cast<Clock::duration>(
              std::chrono::microseconds(next))));
      uint64_t ts = air ? echo.load() : micros();
      memcpy(v->data(), &ts, 8);
      memcpy(v->data() + 8, &sent, 4);
      auto kb = fixed ? fixed : rate.load();
      if (air)
        link.transmit_video_data(0, frame);
      else
        link.transmit_telemetry_data({v, 1, OHDLink::TelemetryPacketType::RC});
      ++sent;
      if (next >= mark) {
        auto rx = received.load();
        auto m = link.measurements()[0];
        std::cout << "SEC " << (mark - start) / 1000000 << " rate=" << kb
                  << " tx=" << sent - last_tx << " rx=" << rx - last_rx
                  << " gaps=" << m.missing << "/" << m.expected
                  << " rejected=" << link.drops() << std::endl;
        last_rx = rx;
        last_tx = sent;
        mark += 1000000;
      }
      next += air ? (bytes * 8000ULL + kb / 2) / kb : 10000;
      if (micros() > next + 2000) next = micros();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(550));
    std::cout << "END sent=" << sent << " received=" << received
              << " bad=" << bad << " rejected=" << link.drops() << std::endl;
  }
  if (!rtt.empty()) {
    std::sort(rtt.begin(), rtt.end());
    std::cout << "RTT_us n=" << rtt.size() << " median=" << rtt[rtt.size() / 2]
              << " p99=" << rtt[rtt.size() * 99 / 100] << std::endl;
  }
  return bad || !received;
}
