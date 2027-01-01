// Lab-only companion to wave_mpp_source. Same AU release pattern each run.
// RC RTT is measured with a dedicated telemetry echo on the Ground clock.
#include <arpa/inet.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

#include "rtp-payload.h"
#include "wave_link.h"
#include "wave_video_mtu.h"
#ifdef WAVE_MPP_CAPTURE
#include "wave_mpp_capture.h"
#endif

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono;
using Bytes = std::vector<uint8_t>;
struct Picture {
  uint32_t us;
  Bytes payload;
};
uint64_t micros() {
  return duration_cast<microseconds>(Clock::now().time_since_epoch()).count();
}
std::vector<Picture> load(unsigned seconds) {
  std::ifstream input("camera.cap", std::ios::binary);
  std::vector<Picture> records;
  uint64_t bytes = 0;
  uint32_t h[2];
  while (input.read(reinterpret_cast<char*>(h), sizeof h)) {
    if (h[0] >= 1000000 * seconds) break;
    bytes += h[1];
    if (!h[1] || h[1] > 1048576 || bytes > 200000000 ||
        records.size() >= 120 * 100 ||
        (records.empty() ? h[0] != 0 : h[0] <= records.back().us))
      throw std::runtime_error("invalid camera record");
    records.push_back({h[0], Bytes(h[1])});
    if (!input.read(reinterpret_cast<char*>(records.back().payload.data()),
                    h[1]))
      throw std::runtime_error("short camera record");
  }
  if (input.bad() || (input.eof() && input.gcount()) || records.empty() ||
      records.back().us + 100000 < 1000000 * seconds)
    throw std::runtime_error("incomplete camera capture");
  return records;
}
struct Packetizer {
  rtp_payload_t callbacks{};
  std::array<uint8_t, 1500> buffer{};
  openhd::FragmentedVideoFrame frame{};
  void* encoder{};
  unsigned slices{};
  Packetizer() {
    callbacks.alloc = [](void* ctx, int n) -> void* {
      auto& b = static_cast<Packetizer*>(ctx)->buffer;
      return n > 0 && unsigned(n) <= b.size() ? b.data() : nullptr;
    };
    callbacks.free = [](void*, void*) {};
    callbacks.packet = [](void* ctx, const void* ptr, int n, uint32_t, int) {
      auto& self = *static_cast<Packetizer*>(ctx);
      auto data = static_cast<const uint8_t*>(ptr);
      if (n < 13 || n > 1496) return -1;
      unsigned type = data[12] & 31;
      if (type == 28) {
        if (n < 15) return -1;
        type = (data[13] & 128) ? (data[13] & 31) : 0;
      }
      if (type == 1 || type == 5) ++self.slices;
      if (type == 5) self.frame.is_idr_frame = true;
      auto packet = std::make_shared<Bytes>(data, data + n);
      (*packet)[1] &= 127;
      self.frame.rtp_fragments.emplace_back(std::move(packet));
      return 0;
    };
    encoder = rtp_payload_encode_create(96, "H264", 0, 0, &callbacks, this);
    if (!encoder) throw std::runtime_error("rtp encoder");
    frame.is_intra_stream = true;
    frame.is_subframe_batch = true;
  }
  Packetizer(const Packetizer&) = delete;
  Packetizer& operator=(const Packetizer&) = delete;
  ~Packetizer() { rtp_payload_encode_destroy(encoder); }
  void encode(uint32_t us, const uint8_t* data, size_t size) {
    frame.rtp_fragments.clear();
    frame.is_idr_frame = false;
    slices = 0;
    if (rtp_payload_encode_input(encoder, data, size,
                                 uint64_t(us) * 90 / 1000) ||
        slices != 2 || frame.rtp_fragments.empty() ||
        frame.is_idr_frame != (us == 0))
      throw std::runtime_error("expected two AVC slices and one initial IDR");
    (*frame.rtp_fragments.back())[1] |= 128;
  }
};
}  // namespace

int main(int argc, char** argv) {
  const bool live = argc == 6 && std::string(argv[5]) == "--live";
  if ((argc != 5 && !live) || std::string(argv[3]) != "12000") return 2;
#ifndef WAVE_MPP_CAPTURE
  if (live) return 2;
#endif
  bool air = std::string(argv[2]) == "air";
  const auto role = std::getenv("WAVE_ROLE");
  const bool passive = !air && role && !std::strcmp(role, "passive");
  unsigned duration = std::stoul(argv[4]);
  if ((!air && std::string(argv[2]) != "ground") || !duration || duration > 120)
    return 2;
  if (live && !air) return 2;
  auto pictures = air && !live ? load(duration) : std::vector<Picture>{};
  int fd = -1;
  sockaddr_in decoder{};
  decoder.sin_family = AF_INET;
  decoder.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  decoder.sin_port = htons(5600);
  if (!air && (fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0)
    return 3;
  // Keep both traces bounded. Never write logs inside the RX callback.
  struct Startup {
    uint32_t pts{};
    uint64_t first_us{}, last_us{};
    size_t packets{};
  };
  const bool timeline = std::getenv("WAVE_MPP_TIMELINE") != nullptr;
  const bool trace_startup =
      timeline || std::getenv("WAVE_MPP_STARTUP_TRACE") != nullptr;
  std::vector<Startup> startup(timeline ? duration * 100 : 12);
  // One writer per array. Read them only after WaveLink joins the RX thread.
  std::vector<uint64_t> generated(timeline && !air && !passive ? duration * 100
                                                               : 0);
  std::vector<uint64_t> arrived(timeline && !passive ? duration * 100 : 0);
  size_t traced = 0;
  unsigned sent = 0, received = 0, bad = 0, rejected = 0, markers = 0;
  uint64_t bytes = 0;
  uint64_t join_us = 0, first_rtp_us = 0, first_sps_us = 0;
  unsigned idr_starts = 0;
  std::vector<uint64_t> rtt, late, handoff;
  Bytes staging;
  const bool bulk = live && !std::getenv("WAVE_MPP_RAW_DMA");
  if (live) {
    handoff.reserve(duration * 64);
    if (bulk) staging.reserve(128 * 1024);
  }
  rtt.reserve(duration * 100);
  late.reserve(duration * 64);
  std::vector<bool> seen(duration * 100);
  {
    join_us = micros();
    WaveLink link(argv[1], air);
    if (link.usage_tx_available() == passive) return 4;
    rtp_packet_setsize(openhd::wave_mtu::clamp(rtp_packet_getsize()));
    Packetizer rtp;
    link.register_on_receive_telemetry_data_cb([&](auto v) {
      // Telemetry echoes on the shared downlink belong to the controller.
      // Its monotonic timestamps cannot be compared to the listener clock.
      if (passive) return;
      if (v->size() != 24) {
        ++bad;
        return;
      }
      uint64_t ts;
      uint32_t seq;
      memcpy(&ts, v->data(), 8);
      memcpy(&seq, v->data() + 8, 4);
      if (seq >= seen.size() || seen[seq]) {
        ++bad;
        return;
      }
      if (timeline) arrived[seq] = micros();
      seen[seq] = true;
      if (air) {
        ++received;
        link.transmit_telemetry_data(
            {v, 1, OHDLink::TelemetryPacketType::Telemetry});
      } else
        rtt.push_back((timeline ? arrived[seq] : micros()) - ts);
    });
    if (!air)
      link.register_on_receive_video_data_cb([&](int i, auto data, int n) {
        if (i || n < 13 || n > 1496 || data[0] != 128 ||
            (data[1] & 127) != 96) {
          ++bad;
          return;
        }
        if (trace_startup) {
          if (!first_rtp_us) first_rtp_us = micros();
          const auto nal = data[12] & 31;
          if (!first_sps_us && nal == 7) first_sps_us = micros();
          if (nal == 5 || (nal == 28 && n > 13 && (data[13] & 0x9f) == 0x85))
            ++idr_starts;
        }
        if (trace_startup && markers < startup.size()) {
          uint32_t stamp;
          memcpy(&stamp, data + 4, sizeof stamp);
          stamp = ntohl(stamp);
          auto now = micros();
          if (!traced || startup[traced - 1].pts != stamp) {
            if (traced < startup.size())
              startup[traced++] = {stamp, now, now, 1};
          } else {
            startup[traced - 1].last_us = now;
            ++startup[traced - 1].packets;
          }
        }
        if (sendto(fd, data, n, MSG_DONTWAIT,
                   reinterpret_cast<sockaddr*>(&decoder), sizeof decoder) != n)
          ++bad;
        markers += bool(data[1] & 128);
        bytes += n;
        ++received;
      });
    auto start = Clock::now() + milliseconds(450);
    if (air) {
      auto publish = [&](uint32_t us, const uint8_t* data, size_t n,
                         uint64_t time_us) {
        late.push_back(time_us);
        auto begin = live || trace_startup ? micros() : 0;
        if (bulk) {
          staging.assign(data, data + n);
          data = staging.data();
        }
        rtp.encode(us, data, n);
        bytes += n;
        sent += rtp.frame.rtp_fragments.size();
        link.transmit_video_data(0, rtp.frame);
        if (live) handoff.push_back(micros() - begin);
        if (trace_startup && traced < startup.size())
          startup[traced++] = {uint32_t(uint64_t(us) * 90 / 1000), begin,
                               micros(), rtp.frame.rtp_fragments.size()};
      };
#ifdef WAVE_MPP_CAPTURE
      if (live) {
        std::this_thread::sleep_until(start);
        wave_bench::capture_mpp(duration, publish);
      }
#endif
      for (const auto& p : pictures) {
        const auto due = start + microseconds(p.us);
        std::this_thread::sleep_until(due);
        publish(p.us, p.payload.data(), p.payload.size(),
                duration_cast<microseconds>(Clock::now() - due).count());
      }
    } else if (!passive) {
      for (; sent < duration * 100; ++sent) {
        std::this_thread::sleep_until(start + milliseconds(10 * sent));
        auto v = std::make_shared<Bytes>(24);
        auto ts = micros();
        if (timeline) generated[sent] = ts;
        memcpy(v->data(), &ts, 8);
        memcpy(v->data() + 8, &sent, 4);
        link.transmit_telemetry_data({v, 1, OHDLink::TelemetryPacketType::RC});
      }
    }
    std::this_thread::sleep_until(start + seconds(duration) +
                                  milliseconds(600));
    rejected = link.drops();
  }
  if (fd != -1) close(fd);
  if (!air && trace_startup) {
    std::cout << "JOIN passive=" << int(passive) << " start_us=" << join_us
              << " rtp_us=" << first_rtp_us << " sps_us=" << first_sps_us
              << " idr_slices=" << idr_starts << std::endl;
  }
  for (size_t i = 0; i < traced; ++i) {
    const auto& x = startup[i];
    std::cout << "STARTUP pts=" << x.pts << " first_us=" << x.first_us
              << " last_us=" << x.last_us << " packets=" << x.packets << '\n';
  }
  for (size_t i = 0; i < arrived.size(); ++i) {
    std::cout << "CONTROL seq=" << i << " sent_us=" << (air ? 0 : generated[i])
              << " received_us=" << arrived[i] << '\n';
  }
  if (!handoff.empty()) {
    std::sort(handoff.begin(), handoff.end());
    std::cout << "HANDOFF_us bulk=" << int(bulk) << " n=" << handoff.size()
              << " median=" << handoff[handoff.size() / 2]
              << " p99=" << handoff[handoff.size() * 99 / 100]
              << " max=" << handoff.back() << std::endl;
  }
  auto& stats = air ? late : rtt;
  std::sort(stats.begin(), stats.end());
  if (!stats.empty())
    std::cout << (live  ? "ENCODE_us"
                  : air ? "RELEASE_us"
                        : "RTT_us")
              << " n=" << stats.size() << " median=" << stats[stats.size() / 2]
              << " p99=" << stats[stats.size() * 99 / 100]
              << " max=" << stats.back() << std::endl;
  std::cout << "CAMERA frames=" << (air ? late.size() : markers)
            << " bytes=" << bytes << std::endl;
  std::cout << "END sent=" << sent << " received=" << received << " bad=" << bad
            << " rejected=" << rejected << std::endl;
  return bad || !received || (passive ? (sent || !markers) : stats.empty());
}
