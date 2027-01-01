// Synthetic IPC load and RC echo. Run with the isolated Wave lab launcher.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include "wave_link.h"
#ifdef OPENHD_WAVE_BENCH_WAKE
extern thread_local uint64_t wave_bench_poll_ns;
#endif

using Clock = std::chrono::steady_clock;
static uint64_t micros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             Clock::now().time_since_epoch())
      .count();
}
int main(int argc, char** argv) {
  if (argc != 5 && (argc != 7 || std::strcmp(argv[5], "--load-at"))) return 2;
  const bool air = std::string(argv[2]) == "air";
  const unsigned fixed = std::stoul(argv[3]), seconds = std::stoul(argv[4]);
  if (fixed > 50000 || !seconds || seconds > 120) return 2;
  constexpr unsigned bytes = 1400;
  std::atomic<unsigned> received{0}, bad{0}, rate{13000};
  std::atomic<uint64_t> echo{0};
  uint64_t previous = 0;
  std::vector<uint64_t> rtt, original, recovered;
  const bool classify = std::getenv("WAVE_CLASSIFY_OMIT") != nullptr;
  const bool bursts = std::getenv("WAVE_PAIR_BURST") != nullptr;
  // Single producer per vector. Never put disk I/O or locks on the echo path.
  // The original Ground timestamp is already part of the synthetic payload.
  struct Mark {
    uint64_t stamp, local;
    unsigned seq;
  };
  const char* trace = std::getenv("WAVE_ECHO_TRACE");
  if (trace && (bursts || !fixed)) return 2;
  std::vector<Mark> tx, rx;
  const auto max_rc = seconds * 100u + 1;
#ifdef OPENHD_WAVE_BENCH_WAKE
  const char* poll_trace = std::getenv("WAVE_BENCH_POLL");
  if (poll_trace && (!trace || air)) return 2;
  std::vector<uint64_t> wakes;
  if (poll_trace) wakes.reserve(max_rc);
#endif
  if (trace) {
    tx.reserve(air ? seconds * (fixed / 11 + 2) : max_rc);
    rx.reserve(max_rc);
    rtt.reserve(max_rc);
  }
  unsigned sent = 0, requests = 0;
  const bool keyframes = std::getenv("WAVE_TEST_IDR") != nullptr;
  std::atomic<bool> automatic{true};
  const bool switch_mode = std::getenv("WAVE_MANUAL_HALFWAY") != nullptr;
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
        const auto now = trace ? micros() : 0;
        echo = ts;
        if (trace) {
          unsigned seq;
          memcpy(&seq, v->data() + 8, 4);
          rx.push_back({ts, now, seq});
        }
        ++received;
      });
      if (!fixed)
        link.start_smartlink(
            1000, 30000, [&](unsigned r) { rate = r; },
            [&] { return automatic.load(); });
    } else {
      link.register_on_receive_video_data_cb([&](int i, auto data, int n) {
        if (i || n != bytes) {
          ++bad;
          return;
        }
        uint64_t ts;
        memcpy(&ts, data + 12, 8);
        if (ts && classify) {
          unsigned seq;
          memcpy(&seq, data + 20, 4);
          (seq % 8 ? original : recovered).push_back(micros() - ts);
        }
        if (ts > previous) {
          previous = ts;
          const auto now = micros();
          rtt.push_back(now - ts);
          if (trace) {
            unsigned video;
            memcpy(&video, data + 20, 4);
            rx.push_back({ts, now, video});
#ifdef OPENHD_WAVE_BENCH_WAKE
            if (poll_trace) wakes.push_back(wave_bench_poll_ns);
#endif
          }
        }
        ++received;
      });
    }
    auto v = std::make_shared<std::vector<uint8_t>>(air ? bytes : 24, 0xa5);
    openhd::FragmentedVideoFrame frame;
    frame.rtp_fragments.push_back(v);
    if (air && bursts)
      frame.rtp_fragments.push_back(std::make_shared<std::vector<uint8_t>>(*v));
    uint64_t start = micros() + 400000;
    if (argc == 7) {
      // Session establishment includes durable storage and can take
      // different amounts of time on each board. Align the load itself.
      using namespace std::chrono;
      const auto target = std::stoll(argv[6]);
      const auto wall = duration_cast<microseconds>(
                            system_clock::now().time_since_epoch())
                            .count();
      if (target <= wall / 1000000 || target > wall / 1000000 + 5) {
        std::cerr << "Missed or invalid load barrier\n";
        return 2;
      }
      start = micros() + (target * 1000000 - wall);
      std::cout << "LOAD_AT target=" << target << " monotonic_us=" << start
                << std::endl;
    }
    const uint64_t end = start + seconds * 1000000ULL;
    uint64_t next = start, mark = start + 1000000;
    unsigned last_rx = 0, last_tx = 0;
    while (next < end) {
      std::this_thread::sleep_until(
          Clock::time_point(std::chrono::duration_cast<Clock::duration>(
              std::chrono::microseconds(next))));
      uint64_t ts = air ? echo.load() : micros();
      const auto offer = trace && air ? micros() : ts;
      const auto drops = trace ? link.drops() : 0;
      auto fill = [&](std::vector<uint8_t>& packet, unsigned seq, bool marker) {
        packet[0] = 0x80;
        packet[1] = 96 | (marker ? 0x80 : 0);
        packet[2] = uint8_t(seq >> 8);
        packet[3] = uint8_t(seq);
        auto picture = seq / (bursts ? 2 : 24);
        for (unsigned j = 0; j < 4; ++j)
          packet[4 + j] = uint8_t(picture >> (24 - j * 8));
        memcpy(packet.data() + 12, &ts, 8);
        memcpy(packet.data() + 20, &seq, 4);
      };
      if (switch_mode && next - start >= seconds * 500000ULL) automatic = false;
      auto kb = fixed ? fixed : (automatic ? rate.load() : 13000u);
      if (air) {
        // Continuous runs model RTP slices with an end marker every 24 packets.
        frame.is_subframe_batch = !bursts;
        fill(*v, sent, !bursts && sent % 24 == 23);
        if (bursts) {
          auto& second = *frame.rtp_fragments[1];
          const auto seq = sent + 1;
          fill(second, seq, true);
          ++sent;
        }
        frame.is_idr_frame = keyframes && sent % 100 < 32;
        requests += link.take_keyframe_request(0);
        link.transmit_video_data(0, frame);
      } else {
        memcpy(v->data(), &ts, 8);
        memcpy(v->data() + 8, &sent, 4);
        link.transmit_telemetry_data({v, 1, OHDLink::TelemetryPacketType::RC});
      }
      if (trace && link.drops() == drops)
        tx.push_back({ts, offer, sent});
      ++sent;
      if (next >= mark) {
        auto rx = received.load();
        auto m = link.measurements()[0];
        std::cout << "SEC " << (mark - start) / 1000000 << " rate=" << kb
                  << " tx=" << sent - last_tx << " rx=" << rx - last_rx
                  << " profile=" << m.profile << " rssi=" << m.rssi
                  << " snr=" << m.snr << " gaps=" << m.missing << "/"
                  << m.expected << " rejected=" << link.drops() << std::endl;
        last_rx = rx;
        last_tx = sent;
        mark += 1000000;
      }
      next +=
          air ? (bytes * (bursts ? 16000ULL : 8000ULL) + kb / 2) / kb : 10000;
      if (micros() > next + 2000) next = micros();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(550));
    std::cout << "END sent=" << sent << " received=" << received
              << " key_requests=" << requests << " bad=" << bad
              << " rejected=" << link.drops() << std::endl;
  }
#ifdef OPENHD_WAVE_BENCH_WAKE
  if (poll_trace) {
    auto* out = std::fopen(poll_trace, "wx");
    if (!out) return 2;
    for (size_t i = 0; i < wakes.size(); ++i)
      std::fprintf(out, "%u,%llu,%llu\n", rx[i].seq,
                   static_cast<unsigned long long>(rx[i].stamp),
                   static_cast<unsigned long long>(wakes[i]));
    std::fprintf(out, "end,%zu\n", wakes.size());
    const bool failed = std::ferror(out);
    if (std::fclose(out) || failed) return 2;
  }
#endif
  if (trace) {
    // tx row order is the Wave stream sequence. seq is the offered index
    // (including rejected offers). A footer detects partial captures.
    auto* out = std::fopen(trace, "wx");
    if (!out) return 2;
    for (auto* rows : {&tx, &rx}) {
      for (const auto& m : *rows)
        std::fprintf(out, "%c,%u,%llu,%llu\n", rows == &tx ? 'T' : 'R', m.seq,
                     static_cast<unsigned long long>(m.stamp),
                     static_cast<unsigned long long>(m.local));
    }
    std::fprintf(out, "%s,%zu,%zu,%u\n", air ? "air" : "ground", tx.size(),
                 rx.size(), sent);
    const bool failed = std::ferror(out);
    if (std::fclose(out) || failed) return 2;
  }
  for (auto* bucket : {&original, &recovered})
    if (!bucket->empty()) {
      auto& samples = *bucket;
      std::sort(samples.begin(), samples.end());
      std::cout << "RTT_us " << (bucket == &original ? "original" : "omitted")
                << " n=" << samples.size()
                << " median=" << samples[samples.size() / 2]
                << " p99=" << samples[samples.size() * 99 / 100] << std::endl;
    }
  if (!rtt.empty()) {
    std::sort(rtt.begin(), rtt.end());
    std::cout << "RTT_us n=" << rtt.size() << " median=" << rtt[rtt.size() / 2]
              << " p99=" << rtt[rtt.size() * 99 / 100] << std::endl;
  }
  return bad || !received;
}
