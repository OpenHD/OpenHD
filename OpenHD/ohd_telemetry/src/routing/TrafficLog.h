#pragma once
#include "mav_include.h"
#include "openhd_telemetry_recorder.h"

namespace openhd::telemetry {
inline void record_mavlink_messages(const std::vector<MavlinkMessage>& frames,
                                    const char* direction, const char* source,
                                    const char* destination) {
  auto& log = TelemetryRecorder::instance();
  if (!log.enabled() || frames.empty()) return;
  const std::string action(direction), from(source), to(destination);
  for (const auto& frame : frames) {
    const auto& m = frame.m;
    log.record_mavlink_message(
        action, from, to, m.sysid, m.compid, m.msgid, m.seq,
        reinterpret_cast<const uint8_t*>(_MAV_PAYLOAD(&m)), m.len);
  }
}
}  // namespace openhd::telemetry
