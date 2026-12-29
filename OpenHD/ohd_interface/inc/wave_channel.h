#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <vector>

namespace wave {
// Stream 6 is already authenticated by Wave. Each transaction has a fresh
// ID. A non-default channel requires continuing bidirectional confirmation.
class Channel {
 public:
  enum Role { Ground, Air, Passive };
  enum Kind : uint8_t { Offer = 1, Ready, Ping, Pong };
  using Packet = std::vector<uint8_t>;
  using Send = std::function<void(const Packet&)>;
  using Tune = std::function<bool(uint8_t)>;
  Channel(Role role, uint8_t base, uint8_t side, Tune allowed, Tune tune,
          Send send)
      : role_(role),
        base_(base),
        side_(side),
        current_(base),
        target_(base),
        allowed_(allowed),
        tune_(tune),
        send_(send) {}
  uint8_t current() const { return current_; }
  uint8_t target() const { return target_; }
  bool ready() const { return phase_ == Stable; }
  bool request(uint8_t channel, uint32_t id, uint64_t now) {
    if (!id || role_ != Ground || !ready() || !allowed_(channel)) return false;
    if (channel == current_) return true;
    start(channel, id, now);
    return true;
  }
  static bool control(const uint8_t* p, size_t n) {
    return n == 12 && p[0] == 'W' && p[1] == 'C' && p[2] == 'H' && p[3] == 1;
  }
  void receive(const Packet& p, uint64_t now) {
    if (!control(p.data(), p.size()) || p[6] != base_ || p[7] != side_) return;
    uint32_t id = 0;
    for (unsigned i = 0; i < 4; ++i) id |= uint32_t(p[8 + i]) << (8 * i);
    if (!id || !allowed_(p[5])) return;
    if (role_ == Air && p[4] == Offer && ready() && id != id_ &&
        current_ != p[5]) {
      start(p[5], id, now);
      return;
    }
    // Upper five bits carry a relative countdown in 10 ms units.
    // Repeated READY messages may advance the deadline but never delay it.
    if (role_ != Air && (p[4] & 7) == Ready && (p[4] >> 3) <= 15) {
      if (role_ == Passive && id != id_) start(p[5], id, now);
      if (phase_ == Prepare && id == id_ && p[5] == target_) {
        auto due = now + 10 * (p[4] >> 3);
        switch_at_ = switch_at_ ? std::min(switch_at_, due) : due;
      }
      return;
    }
    if (id != id_ || p[5] != target_) return;
    if (phase_ == Prepare || current_ != target_) return;
    if (role_ == Air && p[4] == Ping) {
      emit(Pong);
    } else if (role_ == Air || p[4] != Pong) {
      return;
    }
    phase_ = Stable;
    expires_ = now + 2000;
  }
  void tick(uint64_t now) {
    if (ready() && current_ == base_) return;
    if (now >= expires_) {
      fallback();
      return;
    }
    if (phase_ == Prepare && switch_at_ && now >= switch_at_) move(now);
    if (now < next_) return;
    if (phase_ == Prepare) {
      if (role_ == Air) emit(Ready | (((switch_at_ - now) / 10) << 3));
      if (role_ == Ground && !switch_at_) emit(Offer);
      next_ = now + 25;
    } else if (role_ == Ground) {
      emit(Ping);
      next_ = now + (ready() ? 250 : 100);
    }
  }

 private:
  enum Phase { Stable, Prepare, Verify } phase_ = Stable;
  Role role_;
  uint8_t base_, side_, current_, target_;
  uint32_t id_ = 0;
  uint64_t next_ = 0, expires_ = 0, switch_at_ = 0;
  Tune allowed_, tune_;
  Send send_;
  void start(uint8_t channel, uint32_t id, uint64_t now) {
    phase_ = Prepare;
    id_ = id;
    target_ = channel;
    switch_at_ = role_ == Air ? now + 150 : 0;
    expires_ = now + 1500;
    next_ = now;
  }
  void fallback() {
    if (current_ != base_ && !tune_(base_))
      throw std::runtime_error("Wave channel recovery failed");
    target_ = current_ = base_;
    phase_ = Stable;
  }
  void move(uint64_t now) {
    if (!tune_(target_)) {
      fallback();
      return;
    }
    current_ = target_;
    phase_ = Verify;
    expires_ = now + 2000;
    next_ = now;
  }
  void emit(uint8_t kind) {
    if (role_ == Passive) return;
    send_({'W', 'C', 'H', 1, kind, target_, base_, side_, uint8_t(id_),
           uint8_t(id_ >> 8), uint8_t(id_ >> 16), uint8_t(id_ >> 24)});
  }
};
}  // namespace wave
