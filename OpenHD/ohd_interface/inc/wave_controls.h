#pragma once

#include <atomic>

#include "wave_smartlink.h"

namespace wave {
// Each MAVLink write changes one scalar. Only the 10 Hz control path reads
// these settings. The media path continues to use one packed request.
class Controls {
 public:
  enum Key { MCS, FEC, CAP, LOSS };
  explicit Controls(Radio initial)
      : width_(initial.width), mcs_(initial.mcs), fec_(initial.parity) {
    initial.code();
  }
  void configure(unsigned minimum, unsigned maximum, unsigned tolerance) {
    floor_ = minimum;
    ceiling_ = maximum;
    cap_ = maximum;
    loss_ = tolerance;
  }
  unsigned ceiling() const { return ceiling_; }
  bool configured() const { return ceiling_ != 0; }
  bool valid(Key key, int value) const {
    if (value < 0) return false;
    const auto n = unsigned(value);
    switch (key) {
      case MCS:
        if (n > 5) return false;
        break;
      case FEC:
        if (n > 2) return false;
        break;
      case CAP:
        if (!configured() || n < floor_ || n > ceiling_) return false;
        break;
      case LOSS:
        if (!configured() || n > 1000) return false;
        break;
      default:
        return false;
    }
    return true;
  }
  bool set(Key key, int value) {
    if (!valid(key, value)) return false;
    switch (key) {
      case MCS:
        mcs_ = value;
        break;
      case FEC:
        fec_ = value;
        break;
      case CAP:
        cap_ = value;
        break;
      case LOSS:
        loss_ = value;
        break;
    }
    return true;
  }
  unsigned get(Key key) const {
    switch (key) {
      case MCS:
        return mcs_;
      case FEC:
        return fec_;
      case CAP:
        return cap_;
      case LOSS:
        return loss_;
    }
    return 0;
  }
  Radio manual() const { return {mcs_, width_, fec_}; }
  // Last LINK/2 acknowledgement from Wave, not an RF measurement.
  std::atomic<uint16_t> applied{0};

 private:
  const unsigned width_;
  unsigned floor_ = 0, ceiling_ = 0;
  std::atomic<unsigned> mcs_, fec_, cap_{0}, loss_{100};
};
}  // namespace wave
