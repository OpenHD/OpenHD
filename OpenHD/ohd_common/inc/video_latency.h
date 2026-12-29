#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace openhd::video_latency {

inline int64_t monotonic_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Private RTP extension, carried only on picture-ending packets. Existing RTP
// extensions are left intact. The timestamp is the Air queue entry, before FEC.
constexpr std::array<uint8_t, 4> timing_header{0x4f, 0x48, 0x00, 0x02};
constexpr size_t timing_size = timing_header.size() + sizeof(uint64_t);

inline size_t rtp_marker_header_size(const uint8_t* data, size_t size) {
  if (size < 12 || (data[0] >> 6) != 2 || !(data[1] & 0x80)) return 0;
  const size_t header_size = 12 + 4 * (data[0] & 0x0f);
  return size > header_size ? header_size : 0;
}

inline std::shared_ptr<std::vector<uint8_t>> stamp(
    const std::vector<uint8_t>& packet, size_t max_size, int64_t now) {
  const size_t header_size = rtp_marker_header_size(packet.data(), packet.size());
  if (!header_size || (packet[0] & 0x10) ||
      packet.size() + timing_size > max_size) {
    return {};
  }
  auto marked = std::make_shared<std::vector<uint8_t>>();
  marked->reserve(packet.size() + timing_size);
  marked->insert(marked->end(), packet.begin(), packet.begin() + header_size);
  (*marked)[0] |= 0x10;
  marked->insert(marked->end(), timing_header.begin(), timing_header.end());
  for (int shift = 56; shift >= 0; shift -= 8) {
    marked->push_back(static_cast<uint8_t>(static_cast<uint64_t>(now) >> shift));
  }
  marked->insert(marked->end(), packet.begin() + header_size, packet.end());
  return marked;
}

struct PacketTiming {
  size_t header_size;
  int64_t air_us;
};

inline std::optional<PacketTiming> read_stamp(const uint8_t* data, size_t size) {
  const size_t header_size = rtp_marker_header_size(data, size);
  if (!header_size || !(data[0] & 0x10) ||
      size <= header_size + timing_size ||
      !std::equal(timing_header.begin(), timing_header.end(), data + header_size)) {
    return std::nullopt;
  }
  const auto* stamp = data + header_size + timing_header.size();
  uint64_t value = 0;
  for (size_t i = 0; i < sizeof(value); ++i) value = (value << 8) | stamp[i];
  if (value == 0 || value > INT64_MAX / 1000) return std::nullopt;
  return PacketTiming{header_size, static_cast<int64_t>(value)};
}

class ReceiverTiming {
 public:
  static ReceiverTiming& instance() {
    static ReceiverTiming timing;
    return timing;
  }

  // tc1 is read on Air between Ground's request and response. These endpoints
  // bound the clock offset even when uplink and downlink have different delays.
  void clock_response(int64_t sent_us, int64_t air_us, int64_t received_us) {
    if (sent_us <= 0 || air_us <= 0 || received_us < sent_us ||
        received_us - sent_us > 30000) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto delta = received_us - sent_us;
    m_clocks.push_back({sent_us - air_us + delta / 2, (delta + 1) / 2, received_us});
    while (m_clocks.size() > 8) m_clocks.pop_front();
  }

  void picture_end(int stream, int64_t air_us, int64_t ground_us) {
    if (stream < 0 || stream >= static_cast<int>(m_pictures.size())) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto& pictures = m_pictures[stream];
    pictures.push_back({ground_us, air_us});
    while (pictures.size() > 256) pictures.pop_front();
  }

  struct Sample {
    int64_t delay_us;
    int64_t uncertainty_us;
  };

  std::optional<Sample> sample(int stream, int64_t now) {
    if (stream < 0 || stream >= static_cast<int>(m_pictures.size())) return {};
    std::lock_guard<std::mutex> lock(m_mutex);
    const ClockSample* best = nullptr;
    for (const auto& clock : m_clocks) {
      if (now - clock.received_us <= 6000000 &&
          (!best || clock.uncertainty_us <= best->uncertainty_us)) {
        best = &clock;
      }
    }
    if (!best) return {};
    auto& pictures = m_pictures[stream];
    while (!pictures.empty() && now - pictures.front().ground_us > 1000000) {
      pictures.pop_front();
    }
    int64_t total = 0;
    int count = 0;
    for (const auto& picture : pictures) {
      const auto delay = picture.ground_us - picture.air_us - best->offset_us;
      if (delay < -best->uncertainty_us || delay > 2000000) continue;
      total += std::max<int64_t>(0, delay);
      ++count;
    }
    if (!count) return {};
    return Sample{total / count, best->uncertainty_us};
  }

 private:
  struct ClockSample {
    int64_t offset_us;
    int64_t uncertainty_us;
    int64_t received_us;
  };
  struct Picture {
    int64_t ground_us;
    int64_t air_us;
  };
  std::mutex m_mutex;
  std::deque<ClockSample> m_clocks;
  std::array<std::deque<Picture>, 2> m_pictures;
};

}  // namespace openhd::video_latency
