#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>

#include "openhd_rtp.h"
#include "../src/rockchip_stream_utils.h"

// A complete MPP packet can be split before the second slice. Both parts
// share one timestamp and carry a single recovery point and final marker.
static bool check_mpp_slices() {
  const uint8_t au[]{
      0,0,0,1,0x67,0x42,0x80, 0,0,0,1,0x68,0x81,0x80,
      0,0,1,0x06,6,1,0xc4,0x80,
      0,0,0,1,0x41,0x88,0x84,0x55, 0,0,1,0x41,0x33,0x84,0x55};
  const auto cut = openhd::mpp::avc_slices(au, sizeof(au)).second;
  if (cut != sizeof(au) - 7) return false;
  openhd::RTPHelper helper(false);
  helper.enable_early_batches();
  unsigned batches = 0, markers = 0, sequence = 0, recovery = 0, vcl = 0;
  bool good = true;
  helper.set_out_cb([&](const auto& packets) {
    ++batches;
    for (const auto& p : packets) {
      if (p->size() < 13) { good = false; continue; }
      const auto* b = p->data();
      good &= (unsigned(b[2]) << 8 | b[3]) == sequence++;
      good &= (uint32_t(b[4]) << 24 | uint32_t(b[5]) << 16 |
               uint32_t(b[6]) << 8 | b[7]) == 12345;
      if (b[1] & 128) {
        ++markers;
        good &= batches == 2 && p == packets.back();
      }
      recovery += (b[12] & 31) == 6;
      vcl += (b[12] & 31) == 1;
    }
  });
  if (!helper.feed_access_unit_part(au, cut, 12345, false, true) ||
      batches != 1 || markers || vcl != 1 || recovery != 1) return false;
  return helper.feed_access_unit_part(au + cut, sizeof(au) - cut, 12345, true, true) &&
         good && batches == 2 && markers == 1 && vcl == 2 && recovery == 1;
}

static bool check_access_unit_parts(bool hevc) {
  openhd::RTPHelper helper(hevc);
  std::vector<std::vector<std::vector<uint8_t>>> batches;
  helper.set_out_cb([&](const auto& packets) {
    auto& batch = batches.emplace_back();
    for (const auto& packet : packets) batch.push_back(*packet);
  });
  const uint8_t avc_config[]{0, 0, 0, 1, 0x67, 0x42, 0x80,
                             0, 0, 0, 1, 0x68, 0x81, 0x80};
  const uint8_t hevc_config[]{0, 0, 0, 1, 0x40, 1, 0x80,
                              0, 0, 0, 1, 0x42, 1, 0x80,
                              0, 0, 0, 1, 0x44, 1, 0x80};
  const auto* config = hevc ? hevc_config : avc_config;
  const auto config_size = hevc ? sizeof(hevc_config) : sizeof(avc_config);
  std::vector<uint8_t> slice(8000, 0x8a);
  slice[0] = slice[1] = slice[2] = 0;
  slice[3] = 1;
  slice[4] = hevc ? 0x02 : 0x61;
  if (hevc) slice[5] = 1;
  constexpr uint32_t first_timestamp = 0xfffffff0;
  constexpr uint32_t next_timestamp = 0x0020;
  if (!helper.feed_access_unit_part(config, config_size, first_timestamp, false) ||
      !batches.empty() ||
      !helper.feed_access_unit_part(slice.data(), slice.size(), first_timestamp, false) ||
      batches.size() != 1 ||
      helper.feed_access_unit_part(slice.data(), slice.size(), next_timestamp, true) ||
      batches.size() != 1 ||
      !helper.feed_access_unit_part(slice.data(), slice.size(), first_timestamp, true) ||
      !helper.feed_access_unit_part(slice.data(), slice.size(), next_timestamp, false) ||
      !helper.feed_access_unit_part(nullptr, 0, next_timestamp, true) ||
      helper.feed_access_unit_part(nullptr, 0, next_timestamp, true) ||
      batches.size() != 4) {
    return false;
  }
  uint16_t sequence = 0;
  for (size_t batch = 0; batch < batches.size(); ++batch) {
    if (batches[batch].empty()) return false;
    for (size_t i = 0; i < batches[batch].size(); ++i) {
      const auto& p = batches[batch][i];
      const uint32_t timestamp = uint32_t(p[4]) << 24 | uint32_t(p[5]) << 16 |
                                 uint32_t(p[6]) << 8 | p[7];
      const bool last = i + 1 == batches[batch].size();
      const bool marker = (p[1] & 0x80) != 0;
      if (timestamp != (batch < 2 ? first_timestamp : next_timestamp) ||
          (uint16_t(p[2]) << 8 | p[3]) != sequence++ ||
          marker != (last && batch % 2 == 1)) return false;
    }
  }
  for (const auto batch : {0, 1, 2}) {
    const auto& last = batches[batch].back();
    const int kind = hevc ? (last[12] >> 1) & 63 : last[12] & 31;
    if (kind != (hevc ? 49 : 28) || !(last[hevc ? 14 : 13] & 0x40)) return false;
  }
  const auto& tail = batches.back().front();
  if (batches.back().size() != 1 ||
      (hevc ? (tail[12] >> 1) & 63 : tail[12] & 31) != (hevc ? 38 : 12)) return false;
  if (!helper.feed_access_unit_part(slice.data(), slice.size(), 0x40, false)) return false;
  helper.abort_access_unit();
  return helper.feed_access_unit_part(slice.data(), slice.size(), 0x60, true) &&
         batches.size() == 6 && (batches.back().back()[1] & 0x80) != 0;
}

static bool check_hevc_recovery_headers() {
  openhd::RTPHelper helper(true);
  unsigned callbacks = 0;
  bool valid = true;
  const std::vector<uint8_t> expected{
      48 << 1, 1, 0, 3, 0x40, 1, 0x80, 0, 3, 0x42, 1, 0x80,
      0, 3, 0x44, 1, 0x80, 0, 6, 0x4e, 1, 6, 1, 0xc4, 0x80};
  helper.set_out_cb([&](const auto& packets) {
    ++callbacks;
    if (packets.size() != 2) {
      valid = false;
      return;
    }
    const auto& ap = *packets.front();
    const auto& picture = *packets.back();
    valid = valid && ap.size() == 12 + expected.size() &&
            std::equal(expected.begin(), expected.end(), ap.begin() + 12) &&
            (ap[1] & 128) == 0 && picture.size() == 15 &&
            picture[12] == 0x02 && (picture[1] & 128) != 0 &&
            std::equal(ap.begin() + 4, ap.begin() + 8, picture.begin() + 4);
  });
  const uint8_t headers[]{0, 0, 0, 1, 0x40, 1, 0x80, 0, 0, 0, 1, 0x42,
                          1, 0x80, 0, 0, 0, 1, 0x44, 1, 0x80};
  const uint8_t frame[]{0, 0, 0, 1, 0x4e, 1, 6, 1, 0xc4, 0x80,
                        0, 0, 0, 1, 0x02, 1, 0x80};
  helper.feed_multiple_nalu(headers, sizeof(headers));
  for (int i = 0; i < 10; ++i)
    helper.feed_multiple_nalu(frame, sizeof(frame), true);
  return valid && callbacks == 10;
}

static bool check_hevc_prefix_fallback() {
  openhd::RTPHelper helper(true);
  std::vector<std::vector<uint8_t>> received;
  helper.set_out_cb([&](const auto& packets) {
    for (const auto& p : packets)
      received.emplace_back(p->begin() + 12, p->end());
  });
  // An oversized SPS or different temporal ID must not absorb a pending
  // prefix. The final lone PPS must also be flushed before the next input.
  std::vector<uint8_t> large_sps(512, 0x80);
  large_sps[0] = 0x42;
  large_sps[1] = 1;
  const std::vector<std::vector<uint8_t>> expected{
      {0x40, 1, 0x80}, large_sps, {0x44, 1, 0x80},
      {0x4e, 2, 0x80}, {0x44, 1, 0x80}};
  std::vector<uint8_t> input;
  for (const auto& nal : expected) {
    input.insert(input.end(), {0, 0, 0, 1});
    input.insert(input.end(), nal.begin(), nal.end());
  }
  helper.feed_nalu(input.data(), input.size());
  return received == expected;
}

static bool check_hevc_fragments() {
  openhd::RTPHelper helper(true);
  const int capacity = rtp_packet_getsize() - 15;  // 12 RTP + 3 HEVC FU
  std::vector<std::vector<uint8_t>> batch;
  helper.set_out_cb([&](const auto& packets) {
    for (const auto& packet : packets) batch.push_back(*packet);
  });
  // Smallest fragmented NAL, exact multiples, and an uneven final fragment.
  for (int bytes : {capacity + 2, 2 * capacity, 3 * capacity + 1}) {
    std::vector<uint8_t> nal{0, 0, 0, 1, 0x26, 1};
    for (int i = 0; i < bytes; ++i) nal.push_back(1 + i % 255);
    batch.clear();
    helper.feed_nalu(nal.data(), nal.size());
    const size_t count = (bytes + capacity - 1) / capacity;
    if (batch.size() != count) return false;
    size_t offset = 6;
    for (size_t i = 0; i < count; ++i) {
      const auto& p = batch[i];
      const size_t size = bytes / count + (i < bytes % count);
      const bool last = i + 1 == count;
      const int flags = (i == 0 ? 128 : 0) | (last ? 64 : 0);
      if (p.size() != 15 + size || p[12] != (49 << 1) || p[13] != 1 ||
          p[14] != (flags | 19) || bool(p[1] & 128) != last ||
          !std::equal(p.begin() + 15, p.end(), nal.begin() + offset))
        return false;
      offset += size;
    }
  }
  return true;
}

static bool check_early_batches(bool hevc) {
  openhd::RTPHelper helper(hevc);
  std::vector<uint8_t> slice(250000, 0x8a);
  slice[0] = slice[1] = slice[2] = 0;
  slice[3] = 1;
  slice[4] = hevc ? 0x26 : 0x65;
  slice[5] = 1;
  std::vector<std::vector<uint8_t>> reference;
  helper.set_out_cb([&](const auto& packets) {
    for (auto& p : packets) reference.push_back(*p);
  });
  helper.feed_nalu(slice.data(), slice.size());
  helper.enable_early_batches();
  size_t count = 0, batches = 0;
  bool valid = true;
  uint8_t timestamp[4]{};
  helper.set_out_cb([&](const auto& packets) {
    ++batches;
    valid &= helper.split_picture() && (batches == 4 || packets.size() == 32);
    for (const auto& p : packets) {
      if (!count) std::copy_n(p->data() + 4, 4, timestamp);
      const auto& original = reference.at(count);
      valid &= p->size() == original.size() &&
               std::equal(p->begin() + 8, p->end(), original.begin() + 8);
      valid &= std::equal(timestamp, timestamp + 4, p->data() + 4);
      valid &= (((*p)[1] & 128) != 0) == (count + 1 == reference.size());
      valid &= ((*p)[2] * 256 + (*p)[3]) ==
               uint16_t(original[2] * 256 + original[3] + reference.size());
      ++count;
    }
  });
  helper.feed_nalu(slice.data(), slice.size());
  helper.set_out_cb([&](const auto& packets) {
    valid &= !helper.split_picture() && packets.size() == 1 &&
             (packets[0]->at(1) & 128);
    ++batches;
  });
  helper.feed_nalu(slice.data(), 100);
  return valid && batches == 5 && count == reference.size();
}

int main() {
  if (!check_early_batches(false) || !check_early_batches(true)) return 2;
  std::atomic<unsigned> corrupt{0};
  std::atomic<unsigned> ready{0};
  auto stream = [&](uint8_t value, bool h265) {
    openhd::RTPHelper helper(h265);
    uint16_t sequence = 0;
    helper.set_out_cb([&](const auto& packets) {
      for (const auto& packet : packets) {
        const auto& p = *packet;
        if (p.size() < 15) { ++corrupt; continue; }
        const uint16_t actual = uint16_t(p[2]) * 256 + p[3];
        if (actual != sequence++) ++corrupt;
        const size_t offset = h265 ? (((p[12] >> 1) & 63) == 49 ? 15 : 14)
                                  : ((p[12] & 31) == 28 ? 14 : 13);
        for (size_t i = offset; i < p.size(); ++i)
          if (p[i] != value) { ++corrupt; break; }
      }
    });
    std::vector<uint8_t> nal(32000, value);
    nal[0] = nal[1] = nal[2] = 0; nal[3] = 1; nal[4] = 0x65;
    if (h265) { nal[4] = 0x26; nal[5] = 1; }
    ++ready;
    while (ready.load() != 2) std::this_thread::yield();
    for (int i = 0; i < 5000; ++i) helper.feed_nalu(nal.data(), nal.size());
  };
  std::thread first(stream, 0xaa, false), second(stream, 0x55, false);
  first.join(); second.join();
  ready = 0;
  std::thread third(stream, 0xaa, true), fourth(stream, 0x55, true);
  third.join(); fourth.join();

  openhd::RTPHelper helper(false);
  std::vector<uint32_t> timestamps;
  unsigned callbacks = 0, markers = 0, recovery_points = 0, other_sei = 0;
  helper.set_out_cb([&](const auto& packets) {
    ++callbacks;
    for (const auto& p : packets) {
      timestamps.push_back(uint32_t((*p)[4]) << 24 | uint32_t((*p)[5]) << 16 |
                           uint32_t((*p)[6]) << 8 | (*p)[7]);
      markers += ((*p)[1] & 128) != 0;
      if (p->size() >= 14 && ((*p)[12] & 31) == 6) {
        if ((*p)[13] == 6)
          ++recovery_points;
        else
          ++other_sei;
      }
    }
  });
  const uint8_t au[]{
      0,0,0,1,0x67,0x42,0,0x1e,0x95,0xa8,0x28,0x0f,0,0x44,0xfc,0xb8,0x08,0x80,
      0,0,0,1,0x68,0xce,0x06,0xe2,
      0,0,0,1,0x65,0x88,0x84,0x55,
      0,0,0,1,0x65,0x33,0x84,0x55};
  helper.feed_multiple_nalu(au, sizeof(au));
  bool grouped = callbacks == 1 && markers == 1 && timestamps.size() == 4;
  for (auto t : timestamps) grouped = grouped && t == timestamps.front();
  const uint8_t nal[]{0,0,0,1,0x61,0x88,0x84,0x55};
  const auto previous = timestamps.back();
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  helper.feed_nalu(nal, sizeof(nal));
  const uint32_t elapsed = timestamps.back() - previous;
  const bool clock_ok = elapsed >= 1800;  // 30 ms is ~2700 ticks, not 30.
  const uint8_t recovery_au[]{
      0,0,0,1,0x06,0x05,0x01,0x11,0x80,
      0,0,0,1,0x06,0x06,0x01,0xc4,0x80,
      0,0,0,1,0x61,0x88,0x84,0x55};
  helper.feed_multiple_nalu(recovery_au, sizeof(recovery_au));
  const bool sei_opt_in = recovery_points == 0 && other_sei == 0;
  const unsigned callbacks_before_recovery = callbacks;
  const unsigned markers_before_recovery = markers;
  helper.feed_multiple_nalu(recovery_au, sizeof(recovery_au), true);
  const bool recovery_grouped = sei_opt_in && recovery_points == 1 &&
      other_sei == 0 && callbacks == callbacks_before_recovery + 1 &&
      markers == markers_before_recovery + 1 &&
      timestamps.back() == timestamps[timestamps.size() - 2];

  std::cout << "cross-stream corruption=" << corrupt << " grouped_slices="
            << grouped << " RTP_clock_ticks=" << elapsed << '\n';
  const bool avc_parts = check_access_unit_parts(false);
  const bool hevc_parts = check_access_unit_parts(true);
  std::cout << "AVC parts=" << avc_parts << " HEVC parts=" << hevc_parts << '\n';
  const bool hevc_recovery = check_hevc_recovery_headers() && check_hevc_prefix_fallback();
  const bool hevc_fragments = check_hevc_fragments();
  std::cout << "HEVC recovery=" << hevc_recovery
            << " HEVC fragments=" << hevc_fragments << '\n';
  const bool ok = check_mpp_slices() && corrupt == 0 && grouped && clock_ok &&
                  recovery_grouped && avc_parts && hevc_parts && hevc_recovery &&
                  hevc_fragments;
  return ok ? 0 : 1;
}
