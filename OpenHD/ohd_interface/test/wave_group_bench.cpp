// Shielded group bench. 60 bursts/s, 12 Mbit/s, 100 controller updates/s.
// Use dedicated test identities and a local Wave instance per station.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>

#include "wave_link.h"
#include "wave_video_mtu.h"

using namespace std::chrono;
using Bytes = std::vector<uint8_t>;
constexpr unsigned frames = 360, fragments = 18, count = frames * fragments;
constexpr unsigned normal_updates = 600, gap_updates = 1600;
static unsigned size_for(unsigned i) {
  return i % fragments == fragments - 1 ? 1200 : 1400;
}
static std::shared_ptr<Bytes> payload(unsigned i, unsigned n) {
  auto b = std::make_shared<Bytes>(n, uint8_t(i));
  std::memcpy(b->data(), &i, sizeof(i));
  return b;
}

int main(int argc, char** argv) {
  if (argc != 2 || !std::getenv("WAVE_ROLE")) return 2;
  const std::string role = std::getenv("WAVE_ROLE");
  const bool air = role == "air", passive = role == "passive";
  if (!air && !passive && role != "ground") return 2;
  const bool listening_only = std::getenv("WAVE_BENCH_NO_CONTROLLER");
  const bool observe = std::getenv("WAVE_BENCH_RF_GAP");
  const unsigned updates = observe ? gap_updates : normal_updates;
  static_assert(gap_updates <= count && normal_updates <= count);
  unsigned received = 0, invalid = 0, duplicates = 0, sent = 0;
  uint64_t rejected = 0;
  std::array<bool, count> seen{};
  std::atomic<bool> delivered{false};
  {
    WaveLink link(argv[1], air);
    if (link.usage_tx_available() == passive ||
        (air && openhd::wave_mtu::clamp(1434) != 1400))
      return 3;
    if (std::getenv("WAVE_BENCH_LATE_AIR")) {
      if (!passive || link.video_crypto_generation() ||
          link.transmit_update(Bytes(8)))
        return 5;
      link.register_on_receive_video_data_cb([&](int cam, auto d, int n) {
        if (cam == 0 && n == 1400 && link.video_crypto_generation() &&
            std::all_of(d, d + n, [](uint8_t b) { return b == 0; }))
          delivered.store(true);
      });
      std::cout << "WAITING passive" << std::endl;
      const auto deadline = steady_clock::now() + seconds(35);
      while (!delivered.load() && steady_clock::now() < deadline)
        std::this_thread::sleep_for(milliseconds(10));
      return delivered.load() && !link.usage_tx_available() && link.drops() == 1
                 ? 0
                 : 6;
    }
    auto check = [&](const uint8_t* d, unsigned n) {
      unsigned i = 0;
      if (n >= 4) std::memcpy(&i, d, sizeof(i));
      if (i >= (air ? updates : count) || n != (air ? 24 : size_for(i)) ||
          !std::all_of(d + 4, d + n, [i](auto b) { return b == uint8_t(i); })) {
        ++invalid;
      } else if (seen[i]) {
        ++duplicates;
      } else {
        seen[i] = true;
        ++received;
      }
    };
    if (air) {
      link.register_on_receive_telemetry_data_cb(
          [&](auto v) { check(v->data(), v->size()); });
    } else {
      link.register_on_receive_video_data_cb([&](int cam, auto d, int n) {
        if (cam != 0 || n < 4)
          ++invalid;
        else
          check(d, n);
      });
    }
    std::cout << "CLIENT_READY " << role << std::endl;
    const auto start = steady_clock::now();
    if (air) {
      for (unsigned f = 0; f < frames; ++f) {
        openhd::FragmentedVideoFrame frame;
        for (unsigned j = 0; j < fragments; ++j) {
          unsigned i = f * fragments + j;
          frame.rtp_fragments.emplace_back(payload(i, size_for(i)));
        }
        std::this_thread::sleep_until(start + seconds(2) +
                                      microseconds(f * 1000000ULL / 60));
        link.transmit_video_data(0, frame);
        sent += fragments;
      }
    } else {
      if (passive && link.transmit_update(Bytes(8))) return 4;
      for (unsigned i = 0; i < updates; ++i) {
        std::this_thread::sleep_until(start + seconds(1) +
                                      milliseconds(i * 10));
        // A leaked passive command must fail validation even if the
        // corresponding controller command never reached Air.
        const auto seq = passive ? i + updates : i;
        link.transmit_telemetry_data(
            {payload(seq, 24), 1, OHDLink::TelemetryPacketType::RC});
        ++sent;
      }
    }
    const auto duration_ms =
        observe ? (air ? 8300 : 17500) : (air ? 9000 : 10000);
    std::this_thread::sleep_until(start + milliseconds(duration_ms));
    rejected = link.drops();
  }
  std::cout << "GROUP role=" << role << " sent=" << sent
            << " received=" << received << " invalid=" << invalid
            << " duplicate=" << duplicates << " rejected=" << rejected
            << std::endl;
  // The RF observation mode deliberately keeps attempting RC after
  // Air has stopped. Only normal runs qualify the return delivery rate.
  bool delivery = received * 100 >= 99 * (air ? updates : count);
  if (air && observe) delivery = received > 0;
  if (air && listening_only) delivery = !received;
  if (observe) std::cout << "RF_GAP rc_rate_unscored" << std::endl;
  return delivery && !duplicates && !invalid &&
                 rejected == (passive ? updates + 1 : 0)
             ? 0
             : 1;
}
