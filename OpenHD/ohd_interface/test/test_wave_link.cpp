#include <condition_variable>
#include <iostream>

#include "wave_link.h"
int main(int argc, char** argv) {
  if (argc != 3) return 1;
  bool air = std::string(argv[2]) == "air";
  std::mutex m;
  std::condition_variable changed;
  unsigned mask = 0;
  bool invalid = false;
  std::atomic<uint32_t> rate{0};
  WaveLink link(argv[1], air);
  if (air) link.start_smartlink(1000, 9000, [&](uint32_t n) { rate = n; });
  auto check = [&](unsigned s, const uint8_t* d, size_t n) {
    std::lock_guard<std::mutex> guard(m);
    if (n != 80 + s || !std::all_of(d, d + n, [s](auto x) { return x == s; }))
      invalid = true;
    mask |= 1u << s;
    changed.notify_all();
  };
  link.register_on_receive_telemetry_data_cb(
      [&](auto v) { check(v->size() == 80 ? 0 : 2, v->data(), v->size()); });
  link.register_on_receive_video_data_cb(
      [&](int i, auto d, int n) { check(i == 0 ? 1 : 3, d, n); });
  link.register_on_receive_audio_data_cb(
      [&](auto d, int n) { check(4, d, n); });
  link.on_update([&](auto d, size_t n) { check(5, d, n); });
  auto bytes = [](unsigned s) {
    return std::make_shared<std::vector<uint8_t>>(80 + s, s);
  };
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  for (int i = 0; i < 20; i++) {
    link.transmit_telemetry_data(
        {bytes(2), 1, OHDLink::TelemetryPacketType::Telemetry});
    if (air) {
      for (int camera : {0, 1}) {
        openhd::FragmentedVideoFrame frame;
        frame.rtp_fragments.push_back(bytes(camera ? 3 : 1));
        link.transmit_video_data(camera, frame);
      }
      openhd::AudioPacket audio;
      audio.data = bytes(4);
      link.transmit_audio_data(audio);
    } else
      link.transmit_telemetry_data(
          {bytes(0), 1, OHDLink::TelemetryPacketType::RC});
    if (!link.transmit_update(*bytes(5))) return 2;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::unique_lock<std::mutex> guard(m);
  bool ok = changed.wait_for(guard, std::chrono::seconds(2),
                             [&] { return mask == (air ? 37u : 62u); });
  std::cout << "RX mask=" << mask << " rejected=" << link.drops()
            << " bad payload=" << invalid << std::endl;
  guard.unlock();
  if (air) {
    for (int i = 0; i < 30; ++i) {
      auto r = link.measurements();
      if (r[0].profile == 1 && r[1].profile == 1 && r[0].expected &&
          r[1].expected) {
        std::cout << "feedback " << r[0].expected << " " << r[1].expected
                  << std::endl;
        break;
      }
      if (i == 29) return 4;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  } else
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
  if (air) {
    std::this_thread::sleep_for(std::chrono::milliseconds(140));
    std::cout << "recommended " << rate.load() << std::endl;
    if (rate < 1000 || rate > 9000) return 5;
  }
  guard.lock();
  return ok && !invalid && link.video_crypto_generation() != 0 ? 0 : 3;
}
