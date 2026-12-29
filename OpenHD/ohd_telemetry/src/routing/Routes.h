#pragma once
#include "mav_include.h"

namespace openhd::telemetry::routes {
using Batch = std::vector<MavlinkMessage>;

// Preserve OpenHD's forwarding contract. Only these message families are
// consumed locally. In particular, legacy parameters are also forwarded.
inline uint8_t target(const mavlink_message_t& m) {
  switch (m.msgid) {
    case MAVLINK_MSG_ID_FILE_TRANSFER_PROTOCOL: {
      mavlink_file_transfer_protocol_t data{};
      mavlink_msg_file_transfer_protocol_decode(&m, &data);
      return data.target_system;
    }
    case MAVLINK_MSG_ID_COMMAND_LONG: {
      mavlink_command_long_t data{};
      mavlink_msg_command_long_decode(&m, &data);
      return data.target_system;
    }
    case MAVLINK_MSG_ID_GIMBAL_MANAGER_SET_PITCHYAW: {
      mavlink_gimbal_manager_set_pitchyaw_t data{};
      mavlink_msg_gimbal_manager_set_pitchyaw_decode(&m, &data);
      return data.target_system;
    }
    case MAVLINK_MSG_ID_GIMBAL_MANAGER_SET_MANUAL_CONTROL: {
      mavlink_gimbal_manager_set_manual_control_t data{};
      mavlink_msg_gimbal_manager_set_manual_control_decode(&m, &data);
      return data.target_system;
    }
    case MAVLINK_MSG_ID_PARAM_EXT_SET: {
      mavlink_param_ext_set_t data{};
      mavlink_msg_param_ext_set_decode(&m, &data);
      return data.target_system;
    }
    case MAVLINK_MSG_ID_PARAM_EXT_REQUEST_READ: {
      mavlink_param_ext_request_read_t data{};
      mavlink_msg_param_ext_request_read_decode(&m, &data);
      return data.target_system;
    }
    case MAVLINK_MSG_ID_PARAM_EXT_REQUEST_LIST: {
      mavlink_param_ext_request_list_t data{};
      mavlink_msg_param_ext_request_list_decode(&m, &data);
      return data.target_system;
    }
    default:
      return 0;
  }
}

inline int uplink_copies(uint32_t id) {
  switch (id) {
    case MAVLINK_MSG_ID_HEARTBEAT:
      return 1;
    case MAVLINK_MSG_ID_PARAM_EXT_SET:
    case MAVLINK_MSG_ID_PARAM_EXT_REQUEST_LIST:
    case MAVLINK_MSG_ID_PARAM_EXT_REQUEST_READ:
    case MAVLINK_MSG_ID_PARAM_SET:
    case MAVLINK_MSG_ID_PARAM_REQUEST_LIST:
    case MAVLINK_MSG_ID_PARAM_REQUEST_READ:
    case MAVLINK_MSG_ID_FILE_TRANSFER_PROTOCOL:
    case MAVLINK_MSG_ID_COMMAND_LONG:
    case MAVLINK_MSG_ID_COMMAND_INT:
    case MAVLINK_MSG_ID_MISSION_REQUEST_LIST:
    case MAVLINK_MSG_ID_MISSION_REQUEST_INT:
      return 4;
    default:
      return 2;
  }
}

inline Batch uplink(const Batch& input) {
  Batch result;
  result.reserve(input.size());
  for (const auto& frame : input) {
    if (target(frame.m) == OHD_SYS_ID_GROUND) continue;
    result.push_back(frame);
    result.back().recommended_n_injections = uplink_copies(frame.m.msgid);
  }
  return result;
}

inline void prepare_downlink(Batch& frames) {
  for (auto& frame : frames) {
    switch (frame.m.msgid) {
      case MAVLINK_MSG_ID_PARAM_VALUE:
      case MAVLINK_MSG_ID_PARAM_EXT_VALUE:
      case MAVLINK_MSG_ID_FILE_TRANSFER_PROTOCOL:
        frame.recommended_n_injections = 2;
    }
  }
}

// The sink must consume the reference synchronously. A fully forwarded batch
// is borrowed directly. Mixed batches allocate only the forwarded subset.
template <class Keep, class Sink>
void forward(const Batch& input, Keep keep, Sink sink) {
  const auto first = std::find_if_not(input.begin(), input.end(), keep);
  if (first == input.end()) {
    if (!input.empty()) sink(input);
    return;
  }
  Batch selected;
  if (first != input.begin()) {
    selected.reserve(input.size());
    selected.insert(selected.end(), input.begin(), first);
  }
  for (auto it = first + 1; it != input.end(); ++it) {
    if (!keep(*it)) continue;
    if (selected.empty()) selected.reserve(input.end() - it);
    selected.push_back(*it);
  }
  if (!selected.empty()) sink(selected);
}

template <class Sink>
void flight_controller(const Batch& input, Sink sink) {
  forward(
      input,
      [](const auto& frame) {
        const auto& m = frame.m;
        return !(m.msgid == MAVLINK_MSG_ID_HEARTBEAT &&
                 m.sysid == OHD_SYS_ID_GROUND) &&
               target(m) != OHD_SYS_ID_AIR;
      },
      sink);
}

template <class Sink>
void tracker(const Batch& input, uint32_t configured, Sink sink) {
  const bool present = std::any_of(
      input.begin(), input.end(),
      [configured](const auto& f) { return f.m.sysid == configured; });
  const auto source = present ? configured : OHD_SYS_ID_FC_BETAFLIGHT;
  forward(input, [source](const auto& f) { return f.m.sysid == source; }, sink);
}
}  // namespace openhd::telemetry::routes
