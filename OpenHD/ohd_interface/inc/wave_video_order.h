#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace wave {
// One camera, one consumer. Wave publishes originals immediately and can
// repair an earlier fragment later. RTP depayloaders need those in order.
// Copy only behind an actual gap, for at most one FEC group / 2 ms.
class VideoOrder {
  struct Packet {
    std::array<uint8_t, 1496> data;
    uint64_t deadline;
    unsigned size = 0;
  };
  std::array<Packet, 8> slots{};
  uint64_t next = 0, end = 0, due = 0;
  uint32_t timestamp = 0;
  bool started = false;

  template <class Emit>
  void drain(uint64_t now, bool skip, Emit emit) {
    while (next < end) {
      auto& slot = slots[next % slots.size()];
      if (!slot.size && !skip) break;
      if (slot.size && now < slot.deadline) emit(slot.data.data(), slot.size);
      slot.size = 0;
      ++next;
    }
    if (next == end) due = 0;
  }

 public:
  uint64_t deadline() const { return due; }

  template <class Emit>
  void expire(uint64_t now, Emit emit) {
    if (due && now >= due) drain(now, true, emit);
  }

  template <class Emit>
  void push(uint32_t seq, const uint8_t* data, unsigned size, uint64_t now,
            uint64_t expires, Emit emit) {
    if (!started) {
      next = end = seq;
      started = true;
    }
    expire(now, emit);
    if (seq < next || now >= expires || !size || size > slots[0].data.size())
      return;
    if (size < 12 || data[0] >> 6 != 2) {
      drain(now, true, emit);
      if (seq >= next) {
        emit(data, size);
        next = end = uint64_t(seq) + 1;
      }
      return;
    }
    uint32_t ts;
    std::memcpy(&ts, data + 4, sizeof(ts));
    if ((due && ts != timestamp) || seq - next >= slots.size()) {
      // Never hold the next picture behind a damaged one.
      drain(now, true, emit);
      if (seq < next) return;
      next = end = seq;
    }
    if (seq == next) {
      emit(data, size);
      ++next;
      end = std::max(end, next);
      if (due) drain(now, false, emit);
      return;
    }
    auto& slot = slots[seq % slots.size()];
    if (slot.size) return;
    timestamp = ts;
    due = std::min(due ? due : now + uint64_t{2000000}, expires);
    end = std::max(end, uint64_t(seq) + 1);
    slot.deadline = expires;
    slot.size = size;
    std::memcpy(slot.data.data(), data, size);
  }
};
}  // namespace wave
