// Linux lab client for the two-process SmartLink regression. Synthetic RTP
// and RC only. The production link, allocator and feedback loops are reused.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#include "openhd_bandwidth_allocation.hpp"
#include "wave_link.h"

namespace {
using Clock = std::chrono::steady_clock;
uint64_t micros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             Clock::now().time_since_epoch())
      .count();
}
struct Camera {
  std::atomic<int> rate{1000};
  uint64_t credit = 0;
  unsigned sequence = 0;
  void publish(WaveLink& link, int id, unsigned picture) {
    // At 60 fps, kbit/s * 1000 / 480 gives bytes per picture.
    credit += uint64_t(rate.load()) * 1000;
    openhd::FragmentedVideoFrame frame{};
    frame.is_intra_stream = true;
    frame.is_idr_frame = picture % 60 == 0;
    while (credit >= 480 * 1200) {
      credit -= 480 * 1200;
      auto packet = std::make_shared<std::vector<uint8_t>>(1200, 0x55);
      auto b = packet->data();
      b[0] = 128;
      b[1] = 96 | (credit < 480 * 1200 ? 128 : 0);
      b[2] = sequence >> 8;
      b[3] = sequence++;
      memcpy(b + 4, &picture, 4);
      b[12] = id;
      frame.rtp_fragments.push_back(packet);
    }
    if (!frame.rtp_fragments.empty()) link.transmit_video_data(id, frame);
  }
};
}  // namespace

int main(int argc, char** argv) {
  using namespace openhd::bandwidth;
  if (argc != 3) return 2;
  const bool air = std::string(argv[2]) == "air";
  Camera cameras[2];
  Allocator allocator;
  std::atomic<unsigned> received[2]{}, rc{0}, invalid{0};
  std::atomic<uint64_t> max_age{0};
  std::atomic<unsigned> reserve{150};
  WaveLink link(argv[1], air);
  if (air) {
    auto controls = link.radio_controls();
    if (!controls) return 3;
    link.register_on_receive_telemetry_data_cb([&](auto v) {
      if (v->size() != 24) {
        ++invalid;
        return;
      }
      uint64_t stamp;
      memcpy(&stamp, v->data(), 8);
      max_age = std::max(max_age.load(), micros() - stamp);
      ++rc;
    });
    link.start_smartlink(1000, 15000, [&, controls](uint32_t rate) {
      Consumer a{0, Transport::Wave, Priority::Media, Control::Dynamic,
                 true, true, 0, 128, 15000, 70};
      auto b = a;
      b.id = 1;
      b.weight = 30;
      Consumer control{10, Transport::Wave, Priority::Essential, Control::Fixed,
                       true, true, int(reserve.load())};
      const auto now = micros();
      auto s = allocator.calculate(Transport::Wave, rate, true, {a, b, control},
                                   now / 1000);
      const auto m = link.measurements();
      const auto cfg = controls->applied.load();
      cameras[0].rate = s.streams[0].kbits;
      cameras[1].rate = s.streams[1].kbits;
      printf("A,%llu,%u,%u,%u,%d,%d,%d,%d,%d,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%u,%llu,%u\n",
             (unsigned long long)now, cfg & 255u, (cfg >> 8) & 3u, rate,
             s.pool_kbits, s.priority_kbits, s.safety_kbits,
             s.streams[0].kbits, s.streams[1].kbits, m[0].serial, m[0].profile,
             m[0].expected, m[0].missing, m[1].serial, m[1].profile,
             m[1].expected, m[1].missing,
             (unsigned long long)link.video_crypto_generation(), rc.load(),
             (unsigned long long)max_age.load(), invalid.load());
      fflush(stdout);
    });
  } else {
    link.register_on_receive_video_data_cb([&](int cam, auto bytes, int n) {
      if (cam < 0 || cam > 1 || n != 1200 || bytes[12] != cam) {
        ++invalid;
        return;
      }
      ++received[cam];
    });
  }
  const auto start = micros();
  for (unsigned i = 0; link.session_active() && i < (air ? 3600u : 6000u); ++i) {
    const auto now = micros();
    if (air) {
      // Introduce a deterministic essential-traffic reservation step.
      reserve = (now - start) % 4000000 < 2000000 ? 150 : 400;
      for (int c : {0, 1}) cameras[c].publish(link, c, i);
    } else {
      auto bytes = std::make_shared<std::vector<uint8_t>>(24, 0);
      memcpy(bytes->data(), &now, 8);
      link.transmit_telemetry_data({bytes, 1, OHDLink::TelemetryPacketType::RC});
      if (!(i % 10)) {
        printf("G,%llu,%u,%u,%u\n", (unsigned long long)now, received[0].load(),
               received[1].load(), invalid.load());
        fflush(stdout);
      }
    }
    const auto due = start + (i + 1ULL) * 1000000 / (air ? 60 : 100);
    std::this_thread::sleep_until(Clock::time_point(std::chrono::microseconds(due)));
  }
  return invalid ? 4 : 0;
}
