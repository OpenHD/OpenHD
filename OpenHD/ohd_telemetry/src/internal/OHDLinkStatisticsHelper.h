/******************************************************************************
 * OpenHD
 *
 * Licensed under the GNU General Public License (GPL) Version 3.
 *
 * This software is provided "as-is," without warranty of any kind, express or
 * implied, including but not limited to the warranties of merchantability,
 * fitness for a particular purpose, and non-infringement. For details, see the
 * full license in the LICENSE file provided with this source code.
 *
 * Non-Military Use Only:
 * This software and its associated components are explicitly intended for
 * civilian and non-military purposes. Use in any military or defense
 * applications is strictly prohibited unless explicitly and individually
 * licensed otherwise by the OpenHD Team.
 *
 * Contributors:
 * A full list of contributors can be found at the OpenHD GitHub repository:
 * https://github.com/OpenHD
 *
 * © OpenHD, All Rights Reserved.
 ******************************************************************************/

#ifndef OPENHD_OPENHD_OHD_TELEMETRY_SRC_INTERNAL_OHDLINKSTATISTICSHELPER_H_
#define OPENHD_OPENHD_OHD_TELEMETRY_SRC_INTERNAL_OHDLINKSTATISTICSHELPER_H_

#include "../mav_include.h"
#include <cstring>
#include "openhd_action_handler.h"
#include "openhd_external_device.h"
#include "openhd_link_statistics.hpp"

#include <algorithm>
#include <limits>

namespace openhd::LinkStatisticsHelper {

static MavlinkMessage pack_wave(uint8_t sys, uint8_t comp,
                                const uint8_t* data, uint8_t length) {
  mavlink_data96_t payload{};
  if (length > sizeof(payload.data)) return {};
  payload.type = 0x57;
  payload.len = length;
  std::memcpy(payload.data, data, length);
  MavlinkMessage msg{};
  mavlink_msg_data96_encode(sys, comp, &msg.m, &payload);
  return msg;
}

static MavlinkMessage pack_camera_stats(
    const uint8_t system_id, const uint8_t component_id,
    const openhd::LinkActionHandler::CamInfo& cam_info) {
  MavlinkMessage msg;
  mavlink_openhd_camera_status_air_t tmp{};
  tmp.cam_type = cam_info.cam_type;
  tmp.encoding_format = cam_info.encoding_format;
  tmp.air_recording_active = cam_info.air_recording_active;
  tmp.encoding_bitrate_kbits = cam_info.target_bitrate_kbits > 0
                                   ? cam_info.target_bitrate_kbits
                                   : cam_info.encoding_bitrate_kbits;
  tmp.encoding_keyframe_interval = cam_info.encoding_keyframe_interval;
  tmp.stream_w = cam_info.stream_w;
  tmp.stream_h = cam_info.stream_h;
  tmp.stream_fps = cam_info.stream_fps;
  tmp.encoding_format = cam_info.encoding_format;
  tmp.cam_status = cam_info.cam_status;
  tmp.supports_variable_bitrate = cam_info.supports_variable_bitrate;
  tmp.dummy2 = static_cast<int32_t>(
      std::min<uint32_t>(cam_info.measured_bitrate_bps,
                         static_cast<uint32_t>(
                             std::numeric_limits<int32_t>::max())));
  tmp.dummy1 = static_cast<int16_t>(
      std::min<uint16_t>(cam_info.measured_fps,
                         static_cast<uint16_t>(
                             std::numeric_limits<int16_t>::max())));
  mavlink_msg_openhd_camera_status_air_encode(system_id, component_id, &msg.m,
                                              &tmp);
  return msg;
}

static MavlinkMessage generate_msg_analyze_channels_progress(
    uint8_t sys, uint8_t comp,
    const openhd::LinkActionHandler::AnalyzeChannelsResult& page) {
  // A full 30-channel page needs 194 bytes. V2_EXTENSION carries it atomically.
  mavlink_v2_extension_t ext{};
  ext.message_type = 0x5753;
  auto b = ext.payload;
  std::memcpy(b, "WVS1", 4);
  b[4] = page.progress;
  b[5] = page.devourer_survey ? 2 : page.rf_sampled_busy ? 1 : 0;
  auto put = [b](int at, uint16_t v) { b[at] = v; b[at + 1] = v >> 8; };
  put(6, page.rf_batch_id);
  put(8, page.rf_batch_id >> 16);
  put(10, page.rf_page_offset);
  put(12, page.rf_total_channels);
  for (int i = 0; i < 30; ++i) {
    put(14 + i * 6, page.channels_mhz[i]);
    put(16 + i * 6, page.foreign_packets[i]);
    put(18 + i * 6, page.devourer_survey ? page.survey_metrics[i]
                                         : page.rf_busy_centipercent[i]);
  }
  MavlinkMessage msg{};
  mavlink_msg_v2_extension_encode(sys, comp, &msg.m, &ext);
  return msg;
}

static MavlinkMessage generate_msg_scan_channels_progress(
    uint8_t sys, uint8_t comp,
    const openhd::LinkActionHandler::ScanChannelsProgress& scan) {
  uint8_t data[] = {'W', 'V', 'C', '1', uint8_t(scan.progress),
                    uint8_t(scan.channel_mhz), uint8_t(scan.channel_mhz >> 8),
                    uint8_t(scan.channel_width_mhz), uint8_t(scan.success)};
  return pack_wave(sys, comp, data, sizeof(data));
}

static MavlinkMessage generate_sys_status1(
    const uint8_t system_id, const uint8_t component_id,
    openhd::LinkActionHandler& action_handler) {
  MavlinkMessage msg;
  mavlink_openhd_sys_status1_t tmp{};
  tmp.wifi_hotspot_state = action_handler.m_wifi_hotspot_state;
  tmp.wifi_hotspot_frequency = action_handler.m_wifi_hotspot_frequency;
  tmp.ethernet_hotspot_state = action_handler.m_ethernet_hotspot_state;
  tmp.external_devices_count =
      openhd::ExternalDeviceManager::instance().get_external_device_count();
  mavlink_msg_openhd_sys_status1_encode(system_id, component_id, &msg.m, &tmp);
  return msg;
}

}  // namespace openhd::LinkStatisticsHelper
#endif  // OPENHD_OPENHD_OHD_TELEMETRY_SRC_INTERNAL_OHDLINKSTATISTICSHELPER_H_
