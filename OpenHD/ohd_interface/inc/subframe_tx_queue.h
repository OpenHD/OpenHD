#ifndef OPENHD_SUBFRAME_TX_QUEUE_H
#define OPENHD_SUBFRAME_TX_QUEUE_H

#include <optional>

#include "openhd_video_frame.h"

namespace openhd {

// Used by a single producer per stream. All batches from an encoded picture
// carry the same capture time, including the codec headers and end marker.
class SubframeTxQueue {
 public:
  bool discard(const FragmentedVideoFrame& frame) {
    if (!frame.is_subframe_batch || m_rejected_picture != frame.creation_time) {
      m_rejected_picture.reset();
    }
    return m_rejected_picture.has_value();
  }

  void reject(const FragmentedVideoFrame& frame) {
    if (frame.is_subframe_batch) m_rejected_picture = frame.creation_time;
  }

 private:
  std::optional<std::chrono::steady_clock::time_point> m_rejected_picture;
};

}  // namespace openhd
#endif  // OPENHD_SUBFRAME_TX_QUEUE_H
