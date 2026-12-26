#pragma once
#include <algorithm>
#include <mutex>
#include <cstdint>

namespace openhd {
// P401 is an ordered byte stream. Measure missing RTP packets separately
// from radio LDPC errors. Drop the sequence baseline across outages.
class AscentLoss {
 public:
  void receive(const uint8_t* rtp, size_t size, int64_t now) {
    if (size < 12 || rtp[0] >> 6 != 2) return;
    const uint16_t seq = (rtp[2] << 8) | rtp[3];
    const uint32_t source = (uint32_t(rtp[8]) << 24) | (rtp[9] << 16) |
                            (rtp[10] << 8) | rtp[11];
    std::lock_guard<std::mutex> guard(lock);
    if (last >= 0 && now - last < 1000 && source == ssrc) {
      uint16_t delta = seq - previous;
      if (!delta || delta > 65500) return;
      if (delta <= 4096) missing += delta - 1;
    }
    last = now;
    previous = seq;
    ssrc = source;
    ++received;
  }
  int sample() {
    std::lock_guard<std::mutex> guard(lock);
    const auto total = received + missing;
    const int result = total ? int((100ULL * missing + total / 2) / total) : -1;
    missing = received = 0;
    return result;
  }
 private:
  std::mutex lock;
  uint32_t received = 0, missing = 0, ssrc = 0;
  uint16_t previous = 0;
  int64_t last = -1;
};

// CX485 DEV starts each association at 5 MHz. A successful ioctl alone
// doesn't mean that pictures survived the retune. Use video, not heartbeats.
class AscentBandwidth {
 public:
  static constexpr int none = -1;
  void configure(int mode, int width) {
    *this = AscentBandwidth{};
    automatic = mode == 1;
    ceiling = mode < 0 ? none : (automatic && width == -1 ? 5 : width);
    if (ceiling < 0 || ceiling > 5) ceiling = none;
    desired = automatic ? std::min(3, ceiling) : ceiling;
  }
  int tick(int64_t now, bool connected, bool video, int mcs, int actual) {
    if (ceiling == none) return none;
    if (!connected) {
      // A width change itself briefly disconnects. Preserve its trial timer.
      online = false;
      strong = weak = 0;
      if (trial && now >= trial) backoff(now);
      return none;
    }
    if (!online) {
      online = true;
      if (!trial) {
        next = now + 500;
        reapply = true;
        last_video = now;
      }
    }
    if (video) {
      last_video = now;
      if (trial && now >= settle) trial = 0;
    }
    if ((trial && now >= trial) || (!trial && !reapply && now - last_video >= 3500)) {
      backoff(now);
    }
    if (now < next || trial) return none;
    if (reapply) return desired;
    if (desired < 2) return none;
    // The chip may silently restore the boot width on a fast reconnect.
    if (actual >= 2 && actual <= 5 && actual != desired && now >= verify) {
      verify = now + 15000;
      return desired;
    }
    if (!video || mcs < -2 || mcs > 15) {
      strong = weak = 0;
      return none;
    }
    if (mcs >= 8 && now >= cooldown && desired < ceiling) {
      if (!strong) strong = now;
      if (now - strong >= 5000) return desired + 1;
    } else strong = 0;
    if (automatic && mcs <= 3 && desired > 2) {
      if (!weak) weak = now;
      if (now - weak >= 1500) {
        cooldown = now + 30000;
        return desired - 1;
      }
    } else weak = 0;
    return none;
  }
  void result(int64_t now, int width, int rc) {
    if (rc) {
      next = now + 2000;
      if (++failures >= 3) backoff(now);
      return;
    }
    desired = width;
    reapply = false;
    strong = weak = failures = 0;
    settle = now + 1500;
    trial = now + 4500;
    next = now + 5000;
    verify = now + 10000;
  }
 private:
  void backoff(int64_t now) {
    const bool floor = desired <= 2;
    if (!floor) --desired;
    trial = strong = weak = failures = 0;
    cooldown = now + 60000;
    reapply = true;
    next = floor ? now + 10000 : now;
    last_video = now;
  }
  int ceiling = none, desired = none, failures = 0;
  bool automatic = false, online = false, reapply = false;
  int64_t next = 0, trial = 0, settle = 0, last_video = 0;
  int64_t strong = 0, weak = 0, cooldown = 0, verify = 0;
};
}  // namespace openhd
