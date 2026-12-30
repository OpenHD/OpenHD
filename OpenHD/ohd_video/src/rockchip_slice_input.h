#pragma once

#include <rk_mpi.h>
#include <mpp_task.h>

namespace openhd::mpp {
// The blocking encode_put_frame() waits for the task to come back, which
// happens *after* the encoder queues EOI. Keep its one input slot in flight
// while encode_get_packet() drains the slices. The latter also performs
// MPP's partial DMA cache sync on the returned packet.
class SliceInput {
 public:
  SliceInput() = default;
  SliceInput(const SliceInput&) = delete;
  SliceInput& operator=(const SliceInput&) = delete;

  bool submit(MppApi* api, MppCtx ctx, MppFrame& frame, MppPacket& output) {
    if (pending_ || !frame || !acquire(api, ctx)) return false;
    if (mpp_task_meta_set_frame(slot_, KEY_INPUT_FRAME, frame) ||
        (output && mpp_task_meta_set_packet(slot_, KEY_OUTPUT_PACKET, output)) ||
        api->enqueue(ctx, MPP_PORT_INPUT, slot_))
      return false;
    pending_ = frame;
    frame = nullptr;
    output = nullptr;
    slot_ = nullptr;
    return true;
  }

  bool reclaim(MppApi* api, MppCtx ctx) {
    MppFrame returned = nullptr;
    if (!pending_ || !acquire(api, ctx) ||
        mpp_task_meta_get_frame(slot_, KEY_INPUT_FRAME, &returned) ||
        returned != pending_)
      return false;
    mpp_frame_deinit(&pending_);
    return true;
  }

  // On errors MPP may still own the input. Call only after mpp_destroy.
  void retired() {
    slot_ = nullptr;
    if (pending_) mpp_frame_deinit(&pending_);
  }

 private:
  bool acquire(MppApi* api, MppCtx ctx) {
    if (slot_) return true;
    return api->poll(ctx, MPP_PORT_INPUT, static_cast<MppPollType>(250)) >= 0 &&
           !api->dequeue(ctx, MPP_PORT_INPUT, &slot_) && slot_;
  }
  MppTask slot_ = nullptr;
  MppFrame pending_ = nullptr;
};
}  // namespace openhd::mpp
