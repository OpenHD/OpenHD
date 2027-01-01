#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace wave {
// One camera, one consumer. Wave publishes originals immediately and can
// repair an earlier fragment later. RTP depayloaders need those in order.
// Copy only behind an actual gap, for up to 4 ms within one picture.
class VideoOrder {
  struct Packet {
    std::array<uint8_t, 1496> data;
    uint64_t deadline;
    unsigned size = 0;
  };
  // Two USB adapters can deliver several groups before the missing original.
  // Buffer one early RTP batch. The first gap sets the absolute deadline.
  std::array<Packet, 32> slots{};
  uint64_t next = 0, end = 0, due = 0;
  uint32_t timestamp = 0;
  bool started = false;

  template <class Emit>
  void drain(uint64_t now, bool skip, Emit emit) {
    while (next < end) {
      auto& slot = slots[next % slots.size()];
      if (!slot.size && !skip) break;
      if (!slot.size)
        ++stats.skipped;
      else if (now < slot.deadline) {
        ++stats.emitted;
        emit(slot.data.data(), slot.size);
      } else
        ++stats.expired;
      slot.size = 0;
      ++next;
    }
    if (next == end) due = 0;
  }

 public:
  struct {
    unsigned received = 0, emitted = 0, late = 0, expired = 0;
    unsigned timed_out = 0, boundary = 0, overflow = 0;
    unsigned skipped = 0, duplicate = 0, buffered = 0;
  } stats;
  // Forget only the previous session's ordering state. Keep lifetime stats.
  void reset_session() {
    for (auto& slot : slots) slot.size = 0;
    next = end = due = timestamp = 0;
    started = false;
  }
  uint64_t deadline() const { return due; }

  template <class Emit>
  void expire(uint64_t now, Emit emit) {
    if (due && now >= due) {
      ++stats.timed_out;
      drain(now, true, emit);
    }
  }

  template <class Emit>
  void push(uint32_t seq, const uint8_t* data, unsigned size, uint64_t now,
            uint64_t expires, Emit emit) {
    ++stats.received;
    if (!started) {
      // Wave numbers each video stream from zero. When the first FEC
      // group arrives out of order, allow the normal gap window to
      // recover the leading SPS/PPS. Joining later starts immediately.
      const bool initial_group = seq < 8 && size >= 12 && data[0] >> 6 == 2;
      next = end = initial_group ? 0 : seq;
      started = true;
    }
    expire(now, emit);
    if (seq < next) {
      ++stats.late;
      return;
    }
    if (now >= expires || !size || size > slots[0].data.size()) {
      ++stats.expired;
      return;
    }
    if (size < 12 || data[0] >> 6 != 2) {
      drain(now, true, emit);
      if (seq >= next) {
        ++stats.emitted;
        emit(data, size);
        next = end = uint64_t(seq) + 1;
      }
      return;
    }
    uint32_t ts;
    std::memcpy(&ts, data + 4, sizeof(ts));
    if ((due && ts != timestamp) || seq - next >= slots.size()) {
      if (due && ts != timestamp)
        ++stats.boundary;
      else
        ++stats.overflow;
      // Never hold the next picture behind a damaged one.
      drain(now, true, emit);
      if (seq < next) {
        ++stats.late;
        return;
      }
      stats.skipped += seq - next;
      next = end = seq;
    }
    if (seq == next) {
      ++stats.emitted;
      emit(data, size);
      ++next;
      end = std::max(end, next);
      if (due) drain(now, false, emit);
      return;
    }
    auto& slot = slots[seq % slots.size()];
    if (slot.size) {
      ++stats.duplicate;
      return;
    }
    ++stats.buffered;
    timestamp = ts;
    due = std::min(due ? due : now + uint64_t{4000000}, expires);
    end = std::max(end, uint64_t(seq) + 1);
    slot.deadline = expires;
    slot.size = size;
    std::memcpy(slot.data.data(), data, size);
  }
};
}  // namespace wave
