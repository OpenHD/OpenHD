#pragma once

#include <cstring>
#include "mav_include.h"
#include "openhd_video_feedback.h"

namespace openhd {
inline MavlinkMessage pack_video_feedback(const VideoFeedback& v) {
  mavlink_data16_t data{};
  data.type = 0x56;
  data.len = sizeof(v);
  std::memcpy(data.data, &v, sizeof(v));
  MavlinkMessage message;
  thread_local mavlink_status_t status{};
  mavlink_msg_data16_encode_status(OHD_SYS_ID_GROUND, MAV_COMP_ID_ONBOARD_COMPUTER,
                                  &status, &message.m, &data);
  return message;
}

inline bool unpack_video_feedback(const MavlinkMessage& message, VideoFeedback& v) {
  if (message.m.msgid != MAVLINK_MSG_ID_DATA16 ||
      message.m.sysid != OHD_SYS_ID_GROUND ||
      message.m.compid != MAV_COMP_ID_ONBOARD_COMPUTER) return false;
  mavlink_data16_t data{};
  mavlink_msg_data16_decode(&message.m, &data);
  if (data.type != 0x56 || data.len != sizeof(v)) return false;
  std::memcpy(&v, data.data, sizeof(v));
  return v.valid();
}
}  // namespace openhd
