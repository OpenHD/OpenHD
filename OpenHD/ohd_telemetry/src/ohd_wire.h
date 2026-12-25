// SPDX-License-Identifier: GPL-3.0-only
// Wire messages shared by the OpenHD daemon and the Ascent C target.
// Include the OpenHD MAVLink dialect before this header.
#pragma once

static inline void ohd_heartbeat(uint8_t sys, uint8_t comp, mavlink_message_t *out,
                                 uint8_t type) {
  mavlink_msg_heartbeat_pack(sys, comp, out, type, MAV_AUTOPILOT_INVALID, 0, 0,
                             MAV_STATE_ACTIVE);
}

static inline void ohd_timesync_reply(uint8_t sys, uint8_t comp,
                                      mavlink_message_t *out,
                                      const mavlink_message_t *request,
                                      int64_t now_ns, int64_t ts1) {
  mavlink_msg_timesync_pack(sys, comp, out, now_ns, ts1, request->sysid,
                            request->compid);
}
