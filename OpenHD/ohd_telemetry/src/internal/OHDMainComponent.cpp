#include <cmath>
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

#include "OHDMainComponent.h"

#include "wb_video_latency.h"

#include <array>
#include <iostream>
#include <openhd_global_constants.hpp>
#include <utility>

#include "OHDLinkStatisticsHelper.h"
#include "OnboardComputerStatusProvider.h"
#include "openhd_config.h"
#include "openhd_action_handler.h"
#include "openhd_reboot_util.h"
#include "openhd_sock.h"
#include "openhd_spdlog_include.h"
#include "openhd_util_time.h"
#include "openhd_link_usage.hpp"

namespace {
uint8_t link_usage_id(const std::string& name) {
  if (name == "WIFIBROADCAST") return 1;
  if (name == "ETHERNET") return 2;
  if (name == "UART") return 3;
  if (name == "MICROHARD") return 4;
  if (name == "ARTOSYN") return 5;
  if (name == "LTE") return 6;
  if (name == "MLRS") return 7;
  return 0;
}

void put_u32(uint8_t* bytes, std::size_t offset, uint32_t value) {
  for (unsigned int i = 0; i < 4; ++i)
    bytes[offset + i] = static_cast<uint8_t>(value >> (i * 8));
}
}  // namespace

OHDMainComponent::OHDMainComponent(uint8_t parent_sys_id, bool runsOnAir,
    openhd::telemetry::FcFirmwareDetector::Config detection)
    : RUNS_ON_AIR(runsOnAir),
      MavlinkComponent(parent_sys_id, MAV_COMP_ID_ONBOARD_COMPUTER),
      m_heartbeats_interval(RUNS_ON_AIR ? std::chrono::milliseconds(500)
                                        : std::chrono::milliseconds(200)),
      m_onboard_computer_status_interval(RUNS_ON_AIR
                                             ? std::chrono::milliseconds(500)
                                             : std::chrono::milliseconds(200)),
      m_wb_stats_interval(RUNS_ON_AIR ? std::chrono::milliseconds(500)
                                      : std::chrono::milliseconds(200)),
      m_fc_detector(detection) {
  m_console = openhd::log::create_or_get("t_main_c");
  assert(m_console);
  m_onboard_computer_status_provider =
      std::make_unique<OnboardComputerStatusProvider>(true);
  const auto config = openhd::load_config();
  if (!RUNS_ON_AIR && config.GEN_ENABLE_LAST_KNOWN_POSITION) {
    m_last_known_position = std::make_unique<LastKnowPosition>();
  }
}

OHDMainComponent::~OHDMainComponent() {
  if (m_storage_format_thread.joinable()) {
    m_storage_format_thread.join();
  }
}

openhd::telemetry::FcFirmwareDetector::Result OHDMainComponent::fc_firmware_result() {
  std::lock_guard<std::mutex> lock(m_fc_detection_mutex);
  return m_fc_detector.result();
}

std::vector<MavlinkMessage> OHDMainComponent::poll_fc_firmware() {
  std::vector<MavlinkMessage> requests;
  if (!RUNS_ON_AIR) return requests;
  std::lock_guard<std::mutex> lock(m_fc_detection_mutex);
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  for (const auto& request : m_fc_detector.tick(now)) {
    MavlinkMessage message{}; message.m = request; requests.push_back(message);
  }
  const auto& result = m_fc_detector.result();
  const auto description = std::string(openhd::telemetry::FcFirmwareDetector::name(result.firmware)) +
      " (" + result.confidence + "): " + result.evidence + " sys=" +
      std::to_string(result.system) + " comp=" + std::to_string(result.component) +
      " version=" + std::to_string(result.version) + " generation=" + std::to_string(result.generation);
  if (description != m_fc_detection_log) {
    m_console->info("FC firmware: {}", description);
    m_fc_detection_log = description;
  }
  return requests;
}

void OHDMainComponent::set_fc_sys_id(uint8_t sys_id) {
  if (m_configured_fc_sys_id != sys_id) {
    std::lock_guard<std::mutex> lock(m_fc_detection_mutex);
    m_fc_detector.reset("Configured FC system changed");
  }
  m_configured_fc_sys_id = sys_id;
}

std::vector<MavlinkMessage> OHDMainComponent::generate_mavlink_messages() {
  // m_console->debug("InternalTelemetry::generate_mavlink_messages()");
  std::vector<MavlinkMessage> ret;
  auto opt_heartbeat = create_heartbeat_if_needed();
  if (opt_heartbeat.has_value()) {
    ret.push_back(opt_heartbeat.value());
  }
  auto broadcast_stats = create_broadcast_stats_if_needed();
  OHDUtil::vec_append(ret, broadcast_stats);
  // ret.push_back(generateOpenHDVersion());
  // ret.push_back(MExampleMessage::position(mSysId,mCompId));
  //_status_text_accumulator.manually_add_message(RUNS_ON_AIR ? "HelloAir" :
  //"HelloGround");
  const auto logs = generateLogMessages();
  OHDUtil::vec_append(ret, logs);
  OHDUtil::vec_append(ret, take_async_messages());
  auto sync_request = perform_time_synchronisation();
  if (!sync_request.empty()) {
    OHDUtil::vec_append(ret, sync_request);
    const auto now = get_time_microseconds();
    for (int stream = 0; stream < 2; ++stream) {
      if (const auto timing =
              openhd::wb_latency::ReceiverTiming::instance().sample(stream, now)) {
        char text[50]{};
        std::snprintf(text, sizeof(text), "OHDRF%d %lld %lld", stream,
                      static_cast<long long>(timing->delay_us),
                      static_cast<long long>(timing->uncertainty_us));
        MavlinkMessage message{};
        mavlink_msg_statustext_pack(m_sys_id, m_comp_id, &message.m,
                                    MAV_SEVERITY_DEBUG, text, 0, 0);
        ret.push_back(message);
      }
    }
  }
  return ret;
}

std::vector<MavlinkMessage> OHDMainComponent::process_mavlink_messages(
    std::vector<MavlinkMessage> messages) {
  std::vector<MavlinkMessage> ret{};
  for (const auto& msg : messages) {
    switch (msg.m.msgid) {  // NOLINT(cppcoreguidelines-narrowing-conversions)
      case MAVLINK_MSG_ID_TIMESYNC: {
        // makes ping obsolete
        auto response = handle_timesync_message(msg);
        if (response.has_value()) {
          ret.push_back(response.value());
        }
      } break;
      case MAVLINK_MSG_ID_COMMAND_LONG: {
        mavlink_command_long_t command;
        mavlink_msg_command_long_decode(&msg.m, &command);
        if (command.target_system == m_sys_id &&
            command.target_component == m_comp_id) {
          process_command_self(command, msg.m.sysid, msg.m.compid, ret);
        }
        // TODO have an ack response.
      } break;
      case MAVLINK_MSG_ID_OPENHD_WIFBROADCAST_RADIO_SETTINGS: {
        mavlink_openhd_wifbroadcast_radio_settings_t radio_settings;
        mavlink_msg_openhd_wifbroadcast_radio_settings_decode(
            &msg.m, &radio_settings);
        const bool target_matches =
            radio_settings.target_system == m_sys_id &&
            (radio_settings.target_component == 0 ||
             radio_settings.target_component == m_comp_id);
        if (target_matches &&
            openhd::LinkActionHandler::instance()
                .wb_cmd_apply_radio_settings) {
          openhd::LinkActionHandler::RadioSettingsParam param{};
          param.enable_rc_openhd_control =
              radio_settings.enable_rc_openhd_control != 0;
          param.mcs_via_rc_channel = radio_settings.mcs_via_rc_channel;
          param.bw_via_rc_channel = radio_settings.bw_via_rc_channel;
          param.tx_mode_via_rc_channel =
              radio_settings.tx_mode_via_rc_channel;
          const bool success =
              openhd::LinkActionHandler::instance()
                  .wb_cmd_apply_radio_settings(param);
          m_console->debug("OPENHD_WIFBROADCAST_RADIO_SETTINGS result: {}",
                           success);
        }
      } break;
      case MAVLINK_MSG_ID_GLOBAL_POSITION_INT: {
        // Writes last known position to file(s) for crash recovery
        mavlink_global_position_int_t global_position_int;
        mavlink_msg_global_position_int_decode(&msg.m, &global_position_int);
        const double lat =
            static_cast<double>(global_position_int.lat) / 10000000.0;
        const double lon =
            static_cast<double>(global_position_int.lon) / 10000000.0;
        const double alt = global_position_int.relative_alt / 1000.0;
        if (m_last_known_position) {
          m_last_known_position->on_new_position(lat, lon, alt);
        }
      } break;
      default:
        break;
    }
  }
  return ret;
}

std::vector<MavlinkMessage> OHDMainComponent::generate_mav_wb_stats() {
  // m_console->debug("OHDMainComponent::generate_mav_wb_stats");
  const auto latest_stats =
      openhd::LinkActionHandler::instance().get_link_stats();
  const auto now = std::chrono::steady_clock::now();
  if (now - m_last_stats_diagnostic >= std::chrono::seconds(5)) {
    m_last_stats_diagnostic = now;
    std::stringstream details;
    for (size_t i = 0; i < latest_stats.cards.size(); ++i) {
      const auto& card = latest_stats.cards[i];
      details << " card=" << i << ",active=" << card.NON_MAVLINK_CARD_ACTIVE
              << ",type=" << unsigned(card.card_type)
              << ",rssi=" << int(card.rx_rssi)
              << ",ant1=" << int(card.rx_rssi_1) << ",ant2=" << int(card.rx_rssi_2)
              << ",received=" << card.count_p_received << ",metadata=" << card.dummy2;
    }
    m_console->info("telemetry-source-v1 sys={} role_air={} ready={} stats_air={} "
                    "age_ms={} rx_pps={} tx_pps={}{}", m_sys_id, RUNS_ON_AIR,
                    latest_stats.ready, latest_stats.is_air,
                    openhd::LinkActionHandler::instance().get_link_stats_age_ms(),
                    latest_stats.monitor_mode_link.curr_rx_pps,
                    latest_stats.monitor_mode_link.curr_tx_pps, details.str());
  }
  if (!latest_stats.ready) {
    // Not yet updated
    return {};
  }
  std::vector<MavlinkMessage> ret;
  if (RUNS_ON_AIR != latest_stats.is_air) {
    // Happens when wb hasn't updated the stats the first time yet
    m_console->warn("Mismatch air/ground");
    return ret;
  }
  // stats for all the wifi card(s)
  int card_index = 0;
  for (const auto& card_stats : latest_stats.cards) {
    if (!card_stats.NON_MAVLINK_CARD_ACTIVE) {
      // skip non active cards
      continue;
    }
    MavlinkMessage msg = openhd::LinkStatisticsHelper::pack_card(
        m_sys_id, m_comp_id, card_index, card_stats);
    card_index++;
    ret.push_back(msg);
  }
  ret.push_back(openhd::LinkStatisticsHelper::pack_link_general(
      m_sys_id, m_comp_id, latest_stats.monitor_mode_link));
  ret.push_back(openhd::LinkStatisticsHelper::pack_tele(
      m_sys_id, m_comp_id, latest_stats.telemetry));
  if (RUNS_ON_AIR) {
    for (const auto& stats : latest_stats.stats_wb_video_air) {
      ret.push_back(openhd::LinkStatisticsHelper::pack_vid_air(
          m_sys_id, m_comp_id, stats));
    }
    ret.push_back(openhd::LinkStatisticsHelper::pack_vid_air_fec_performance(
        m_sys_id, m_comp_id, latest_stats.air_fec_performance));
  } else {
    for (const auto& ground_video : latest_stats.stats_wb_video_ground) {
      ret.push_back(openhd::LinkStatisticsHelper::pack_vid_gnd(
          m_sys_id, m_comp_id, ground_video));
    }
    ret.push_back(openhd::LinkStatisticsHelper::pack_vid_gnd_fec_performance(
        m_sys_id, m_comp_id, latest_stats.gnd_fec_performance));
    ret.push_back(
        openhd::LinkStatisticsHelper::
            pack_mavlink_openhd_wifbroadcast_gnd_operating_mode(
                m_sys_id, m_comp_id, latest_stats.gnd_operating_mode));
    if (openhd::LinkActionHandler::instance().wb_get_supported_channels !=
        nullptr) {
      auto channels =
          openhd::LinkActionHandler::instance().wb_get_supported_channels();
      ret.push_back(openhd::LinkStatisticsHelper::
                        generate_msg_openhd_wifibroadcast_supported_channels(
                            m_sys_id, m_comp_id, channels));
    }
    auto progress_y =
        openhd::LinkActionHandler::instance().get_scan_channels_progress();
    for (auto& progress : progress_y) {
      ret.push_back(
          openhd::LinkStatisticsHelper::generate_msg_scan_channels_progress(
              m_sys_id, m_comp_id, progress));
    }
  }
    auto progress_x =
        openhd::LinkActionHandler::instance().get_analyze_results();
    for (auto& progress : progress_x) {
      ret.push_back(
          openhd::LinkStatisticsHelper::generate_msg_analyze_channels_progress(
              m_sys_id, m_comp_id, progress));
    }
  return ret;
}

std::vector<MavlinkMessage> OHDMainComponent::generate_mav_link_usage_stats() {
  std::vector<MavlinkMessage> messages;
  auto samples = openhd::link_usage::Registry::instance().sample();
  const auto latest = openhd::LinkActionHandler::instance().get_link_stats();
  for (auto& sample : samples) {
    const auto link_id = link_usage_id(sample.link_name);
    if (link_id == 0 || (!RUNS_ON_AIR && link_id != 2)) continue;
    if (link_id == 1 && latest.ready && latest.is_air == RUNS_ON_AIR &&
        latest.monitor_mode_link.curr_rate_kbits > 0) {
      sample.capacity_bps =
          static_cast<uint32_t>(latest.monitor_mode_link.curr_rate_kbits) * 1000;
      // The WB transmitter's measured rate also includes FEC and framing
      // bytes absent from the application payload counters. Account for that
      // remainder explicitly so the stacked bar adds up to the reported total.
      if (latest.monitor_mode_link.curr_tx_bps > 0 &&
          static_cast<uint32_t>(latest.monitor_mode_link.curr_tx_bps) >
              sample.total_bps) {
        const auto overhead = static_cast<uint32_t>(
            latest.monitor_mode_link.curr_tx_bps) - sample.total_bps;
        sample.category_bps[static_cast<std::size_t>(
            openhd::link_usage::Category::Other)] += overhead;
        sample.total_bps += overhead;
      }
    }

    // DATA96/OHLU v1: magic, version, link, category count, flags,
    // total_bps, capacity_bps, then seven (category id, rate_bps) tuples.
    mavlink_data96_t payload{};
    payload.type = openhd::link_usage::kMavlinkDataType;
    constexpr int category_count = 7;
    constexpr int trailer = 16 + category_count * 5;
    static_assert(trailer + 44 <= 96, "Allocation trailer must fit DATA96");
    payload.len = trailer;
    std::memcpy(payload.data, "OHLU", 4);
    payload.data[4] = openhd::link_usage::kPayloadVersion;
    payload.data[5] = link_id;
    payload.data[6] = category_count;
    payload.data[7] = 0;
    put_u32(payload.data, 8, sample.total_bps);
    put_u32(payload.data, 12, sample.capacity_bps);
    for (uint8_t category = 1; category <= category_count; ++category) {
      const std::size_t offset = 16 + (category - 1) * 5;
      payload.data[offset] = category;
      put_u32(payload.data, offset + 1, sample.category_bps[category]);
    }
    if (RUNS_ON_AIR && (link_id == 1 || link_id == 2 || link_id == 4 ||
                        link_id == 5 || link_id == 6)) {
      auto allocation = openhd::bandwidth::Store::instance().read(static_cast<openhd::bandwidth::Transport>(link_id));
      if (!allocation.enabled) {
        for (unsigned i = 0; i < 2; ++i) {
          const auto info = openhd::LinkActionHandler::instance().get_cam_info(i);
          allocation.streams[i].active = info.active && info.cam_status == 1;
          allocation.streams[i].controllable = info.supports_variable_bitrate != 0;
          allocation.streams[i].kbits = 0;
        }
      }
      std::memcpy(payload.data + trailer, "BWA1", 4);
      const uint32_t fields[] = {uint32_t(allocation.capacity_kbits), uint32_t(allocation.priority_kbits),
          uint32_t(allocation.fixed_kbits), uint32_t(allocation.safety_kbits), uint32_t(allocation.pool_kbits),
          uint32_t(allocation.fixed_measured_kbits), uint32_t((allocation.available ? 1 : 0) | (allocation.overcommitted ? 2 : 0) | (allocation.waiting ? 4 : 0) | (allocation.enabled ? 8 : 0))};
      for (std::size_t i = 0; i < 7; ++i) put_u32(payload.data, trailer + 4 + i * 4, fields[i]);
      for (unsigned i = 0; i < 2; ++i) {
        const auto& stream = allocation.streams[i];
        payload.data[trailer + 32 + i * 6] = (stream.active ? 1 : 0) | (stream.controllable ? 2 : 0);
        payload.data[trailer + 33 + i * 6] = stream.percent;
        put_u32(payload.data, trailer + 34 + i * 6, stream.kbits);
      }
      payload.len = trailer + 44;
      if (sample.has_ethernet_metrics) {
        MavlinkMessage allocation_message;
        mavlink_msg_data96_encode(m_sys_id, m_comp_id, &allocation_message.m, &payload);
        messages.push_back(allocation_message);
      }
    }
    if (sample.has_ethernet_metrics) {
      const auto& metrics = sample.ethernet_metrics;
      std::memcpy(payload.data + trailer, "ETH1", 4);
      const uint32_t fields[] = {metrics.tx_bps, metrics.rx_bps, metrics.tx_pps,
          metrics.rx_pps, metrics.rtt_us, metrics.jitter_us,
          metrics.probe_loss_permille, metrics.send_errors, metrics.port_duplex};
      for (std::size_t i = 0; i < 9; ++i) put_u32(payload.data, trailer + 4 + i * 4, fields[i]);
      payload.len = trailer + 40;
    }
    MavlinkMessage message;
    mavlink_msg_data96_encode(m_sys_id, m_comp_id, &message.m, &payload);
    messages.push_back(message);
  }
  return messages;
}

static mavlink_message_t create_mavlink_log_message(
    const openhd::log::MavlinkLogMessage& msg, uint8_t sys_id,
    uint8_t comp_id) {
  mavlink_message_t ret;
  mavlink_statustext_t mavlink_statustext;
  mavlink_statustext.id = 0;
  mavlink_statustext.chunk_seq = 0;
  mavlink_statustext.severity = msg.level;
  std::memcpy(&mavlink_statustext.text, msg.message, 50);
  mavlink_msg_statustext_encode(sys_id, comp_id, &ret, &mavlink_statustext);
  return ret;
}

static uint32_t parse_scan_channel_widths_param(float param2) {
  const int raw = static_cast<int>(param2);
  const uint32_t bit5 = openhd::LinkActionHandler::scan_channel_width_bit(5);
  const uint32_t bit10 = openhd::LinkActionHandler::scan_channel_width_bit(10);
  const uint32_t bit20 = openhd::LinkActionHandler::scan_channel_width_bit(20);
  const uint32_t bit40 = openhd::LinkActionHandler::scan_channel_width_bit(40);
  const uint32_t bit80 = openhd::LinkActionHandler::scan_channel_width_bit(80);
  const uint32_t allowed = bit5 | bit10 | bit20 | bit40 | bit80;
  if (raw <= 0) {
    return bit20;
  }
  if (raw == 1) {
    // Legacy: "1 bandwidth" meant 20 MHz only.
    return bit20;
  }
  if (raw == 2) {
    // Legacy: "2 bandwidths" meant 20 + 40 MHz.
    return bit20 | bit40;
  }
  if (raw == 5 || raw == 10 || raw == 20 || raw == 40 || raw == 80) {
    return openhd::LinkActionHandler::scan_channel_width_bit(raw);
  }
  // Allow passing an explicit bitmask (future-proof).
  if (raw > 0 && raw <= 0x1F) {
    const uint32_t mask = static_cast<uint32_t>(raw) & allowed;
    if (mask != 0) {
      return mask;
    }
  }
  return bit20;
}

std::vector<MavlinkMessage> OHDMainComponent::generateLogMessages() {
  // return m_status_text_accumulator->get_mavlink_messages(m_sys_id,m_comp_id);
  auto messages =
      openhd::log::MavlinkLogMessageBuffer::instance().dequeue_log_messages();
  std::vector<MavlinkMessage> ret;
  ret.reserve(messages.size());
  for (auto& message : messages) {
    ret.push_back(MavlinkMessage{
        create_mavlink_log_message(message, m_sys_id, m_comp_id)});
  }
  return ret;
}

MavlinkMessage OHDMainComponent::generate_ohd_version() const {
  MavlinkMessage msg;
  mavlink_msg_openhd_version_message_pack(
      m_sys_id, m_comp_id, &msg.m, openhd::MAJOR_VERSION, openhd::MINOR_VERSION,
      openhd::PATCH_VERSION, openhd::RELEASE_TYPE, openhd::RC_VERSION);
  return msg;
}

MavlinkMessage OHDMainComponent::ack_command(const uint8_t source_sys_id,
                                             const uint8_t source_comp_id,
                                             uint16_t command_id,
                                             bool success) {
  MavlinkMessage ret{};
  const auto result = success ? MAV_RESULT_ACCEPTED : MAV_RESULT_UNSUPPORTED;
  mavlink_msg_command_ack_pack(m_sys_id, m_comp_id, &ret.m, command_id, result,
                               255, 0, source_sys_id, source_comp_id);
  return ret;
}

MavlinkMessage OHDMainComponent::ack_command_result(
    const uint8_t source_sys_id, const uint8_t source_comp_id,
    const uint16_t command_id, const uint8_t result, const uint8_t progress) {
  MavlinkMessage ret{};
  mavlink_msg_command_ack_pack(m_sys_id, m_comp_id, &ret.m, command_id, result,
                               progress, 0, source_sys_id, source_comp_id);
  return ret;
}

std::vector<MavlinkMessage> OHDMainComponent::take_async_messages() {
  std::vector<MavlinkMessage> result;
  std::lock_guard<std::mutex> lock(m_async_messages_mutex);
  while (!m_async_messages.empty()) {
    result.push_back(m_async_messages.front());
    m_async_messages.pop();
  }
  return result;
}

void OHDMainComponent::start_storage_action(
    const uint8_t source_sys_id, const uint8_t source_comp_id,
    const uint16_t command_id, const uint8_t storage_id,
    const std::string& action) {
  std::lock_guard<std::mutex> lock(m_storage_format_mutex);
  if (m_storage_format_thread.joinable()) {
    m_storage_format_thread.join();
  }
  m_storage_format_owner_sys_id = source_sys_id;
  m_storage_format_owner_comp_id = source_comp_id;
  m_storage_action_command_id = command_id;
  m_storage_action_id = storage_id;
  m_storage_action_name = action;
  m_storage_format_completed = false;
  m_storage_format_running = true;
  m_console->info("Storage action {} started for ID {}", action, storage_id);
  m_storage_format_thread =
      std::thread([this, source_sys_id, source_comp_id, command_id, storage_id,
                   action]() {
    const auto timeout = action == "migrate" ? std::chrono::minutes(30)
                                              : std::chrono::minutes(2);
    const auto result =
        openhd::request_sysutil_storage_action(storage_id, action, timeout);
    const auto final_ack = ack_command_result(
        source_sys_id, source_comp_id, command_id,
        result.ok ? MAV_RESULT_ACCEPTED : MAV_RESULT_FAILED);
    const auto refreshed_storage = generate_storage_information();
    {
      std::lock_guard<std::mutex> queue_lock(m_async_messages_mutex);
      m_async_messages.push(final_ack);
      for (const auto& message : refreshed_storage) {
        m_async_messages.push(message);
      }
    }
    if (result.ok) {
      m_console->info("Storage action complete: {}", result.message);
    } else {
      m_console->error("Storage action failed: {}", result.message);
    }
    m_storage_format_result =
        result.ok ? MAV_RESULT_ACCEPTED : MAV_RESULT_FAILED;
    m_storage_format_completed_at = std::chrono::steady_clock::now();
    m_storage_format_completed = true;
    m_storage_format_running = false;
  });
}

std::vector<MavlinkMessage> OHDMainComponent::generate_storage_information() {
  const auto entries = openhd::request_sysutil_storage_list();
  if (!entries) {
    return {};
  }
  std::vector<MavlinkMessage> messages;
  messages.reserve(entries->size());
  for (const auto& entry : *entries) {
    if ((entry.device.find("mmcblk") != std::string::npos && entry.kind == "part") ||
        (entry.device.find("mmcblk") == std::string::npos && entry.kind == "disk")) {
      continue;
    }
    const bool is_disk = entry.kind == "disk";
    const float total_mib =
        static_cast<float>(entry.size_bytes / 1048576.0);
    const float available_mib = static_cast<float>(
        (is_disk ? entry.unallocated_bytes : entry.free_bytes) / 1048576.0);
    const float used_mib =
        available_mib <= total_mib ? total_mib - available_mib : 0.0F;
    const uint8_t status =
        is_disk ? STORAGE_STATUS_NOT_SUPPORTED
                : (entry.filesystem.empty() ? STORAGE_STATUS_UNFORMATTED
                                            : STORAGE_STATUS_READY);
    const std::string name = std::string(is_disk ? "D " : "P ") +
                             (entry.internal ? "I " : "U ") + entry.device;
    std::array<char, 32> storage_name{};
    std::memcpy(storage_name.data(), name.data(),
                std::min(name.size(), storage_name.size() - 1));
    MavlinkMessage message{};
    mavlink_msg_storage_information_pack(
        m_sys_id, m_comp_id, &message.m, 0, entry.id,
        static_cast<uint8_t>(entries->size()), status, total_mib, used_mib,
        available_mib,
        static_cast<float>((entry.can_create_partition ? 1 : 0) |
                           (entry.can_resize_partition ? 2 : 0) |
                           (entry.can_format ? 4 : 0) |
                           (entry.can_mount ? 8 : 0) |
                           (entry.can_repartition ? 16 : 0)),
        0.0F,
        is_disk ? STORAGE_TYPE_HD : STORAGE_TYPE_OTHER, storage_name.data(),
        entry.mounted_at_video
            ? STORAGE_USAGE_FLAG_SET | STORAGE_USAGE_FLAG_VIDEO
            : STORAGE_USAGE_FLAG_SET);
    messages.push_back(message);
  }
  return messages;
}

std::optional<MavlinkMessage> OHDMainComponent::handle_timesync_message(
    const MavlinkMessage& message) {
  const auto msg = message.m;
  assert(msg.msgid == MAVLINK_MSG_ID_TIMESYNC);
  mavlink_timesync_t tsync;
  mavlink_msg_timesync_decode(&msg, &tsync);
  // m_console->debug(
  //     "Got timesync message target_system:{} target_component:{} "
  //     "ts1{} tc1{}",
  //     tsync.target_system, tsync.target_component, tsync.ts1, tsync.tc1);
  if (tsync.tc1 == 0) {
    // request, pack response
    mavlink_timesync_t rsync{};
    rsync.tc1 = get_time_microseconds() * 1000;
    rsync.ts1 = tsync.ts1;
    rsync.target_system = msg.sysid;
    rsync.target_component = msg.compid;
    mavlink_message_t response_message;
    mavlink_msg_timesync_encode(m_sys_id, m_comp_id, &response_message, &rsync);
    return MavlinkMessage{response_message};
  } else if (tsync.target_system == m_sys_id &&
             tsync.target_component == m_comp_id &&
             msg.sysid == OHD_SYS_ID_AIR) {
    handle_timesync_response_self(tsync);
  } else {
    m_console->debug(
        "Cannot handle timesync message target_system:{} target_component:{} "
        "ts1{} tc1{}",
        tsync.target_system, tsync.target_component, tsync.ts1, tsync.tc1);
  }
  return std::nullopt;
}

void OHDMainComponent::check_fc_messages_for_actions(
    const std::vector<MavlinkMessage>& messages) {
  const auto fc_sys_id = m_configured_fc_sys_id.load();
  for (const auto& msg : messages) {
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    {
      std::lock_guard<std::mutex> lock(m_fc_detection_mutex);
      if (RUNS_ON_AIR && (msg.m.sysid == fc_sys_id || msg.m.sysid == OHD_SYS_ID_FC_BETAFLIGHT))
        m_fc_detector.receive(msg.m, now);
    }
    if (msg.m.msgid == MAVLINK_MSG_ID_HEARTBEAT &&
        !openhd::telemetry::FcFirmwareDetector::is_fc_heartbeat(msg.m)) continue;
    if (msg.m.msgid == MAVLINK_MSG_ID_HEARTBEAT) {
      // This is mainly for the user to debug
      if (RUNS_ON_AIR && (msg.m.sysid == fc_sys_id ||
                          msg.m.sysid == OHD_SYS_ID_FC_BETAFLIGHT)) {
        m_air_fc_sys_id = msg.m.sysid;
      }
      // We filter a bit more to not accidentally set armed state
      if ((msg.m.sysid == fc_sys_id) ||
          (msg.m.sysid == OHD_SYS_ID_FC_BETAFLIGHT)) {
        mavlink_heartbeat_t heartbeat;
        mavlink_msg_heartbeat_decode(&msg.m, &heartbeat);
        const auto mode = (MAV_MODE_FLAG)heartbeat.base_mode;
        const bool armed = (mode & MAV_MODE_FLAG_SAFETY_ARMED);
        openhd::ArmingStateHelper::instance().update_arming_state_if_changed(
            armed);
      }
    }
    // We only change the mcs on the air unit (since downlink is the only thing
    // that requires 'higher' bandwidth)
    if (RUNS_ON_AIR) {
      if ((msg.m.sysid == fc_sys_id) ||
          (msg.m.sysid == OHD_SYS_ID_FC_BETAFLIGHT)) {
        if (msg.m.msgid == MAVLINK_MSG_ID_RC_CHANNELS) {
          mavlink_rc_channels_t rc_channels;
          mavlink_msg_rc_channels_decode(&msg.m, &rc_channels);
          const auto tmp = mavlink_msg_rc_channels_to_array(rc_channels);
          openhd::FCRcChannelsHelper::instance().update_rc_channels(tmp);
        } else if (msg.m.msgid == MAVLINK_MSG_ID_RC_CHANNELS_RAW) {
          mavlink_rc_channels_raw_t rc_channels;
          mavlink_msg_rc_channels_raw_decode(&msg.m, &rc_channels);
          const auto tmp = mavlink_msg_rc_channels_raw_to_array(rc_channels);
          openhd::FCRcChannelsHelper::instance().update_rc_channels(tmp);
        }
      }
    }
  }
}

std::optional<MavlinkMessage> OHDMainComponent::create_heartbeat_if_needed() {
  const auto elapsed = std::chrono::steady_clock::now() - m_last_heartbeat;
  if (elapsed >= m_heartbeats_interval) {
    m_last_heartbeat = std::chrono::steady_clock::now();
    return MavlinkComponent::create_heartbeat();
  }
  return std::nullopt;
}

std::vector<MavlinkMessage>
OHDMainComponent::create_broadcast_stats_if_needed() {
  std::vector<MavlinkMessage> ret;
  const auto now = std::chrono::steady_clock::now();
  const auto elapsed_onboard_computer_status = now - m_last_onboard_computer;
  if (elapsed_onboard_computer_status > m_onboard_computer_status_interval) {
    m_last_onboard_computer = now;
    std::optional<OnboardComputerStatusProvider::ExtraUartInfo> opt_uart_info =
        std::nullopt;
    if (RUNS_ON_AIR) {
      opt_uart_info = OnboardComputerStatusProvider::ExtraUartInfo{
          m_air_fc_sys_id.load(), 0};
    }
    OnboardComputerStatusProvider::ExtraUartInfo extra{m_air_fc_sys_id};

    // Updated to use the vector return
    auto messages = m_onboard_computer_status_provider
                        ->get_current_status_as_mavlink_messages(
                            m_sys_id, m_comp_id, opt_uart_info);
    OHDUtil::vec_append(ret, messages);

    ret.push_back(openhd::LinkStatisticsHelper::generate_sys_status1(
        m_sys_id, m_comp_id, openhd::LinkActionHandler::instance()));
  }
  {
    const auto elapsed_version = now - m_last_version_message_tp;
    if (elapsed_version > m_version_message_interval) {
      m_last_version_message_tp = now;
      ret.push_back(generate_ohd_version());
    }
  }
  const auto elapsed_wb = now - m_last_wb_stats;
  if (elapsed_wb > m_wb_stats_interval) {
    m_last_wb_stats = now;
    OHDUtil::vec_append(ret, generate_mav_wb_stats());
    OHDUtil::vec_append(ret, generate_mav_link_usage_stats());
    if (RUNS_ON_AIR) {
      constexpr uint8_t component_ids[] = {MAV_COMP_ID_CAMERA, MAV_COMP_ID_CAMERA2};
      const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                              now.time_since_epoch()).count();
      for (uint8_t index = 0; index < 2; ++index) {
        const auto camera = openhd::LinkActionHandler::instance().get_cam_info(index);
        if (!camera.active) continue;
        const auto component_id = component_ids[index];
        ret.push_back(openhd::LinkStatisticsHelper::pack_camera_stats(
            m_sys_id, component_id, camera));
        const auto& latency = camera.latency;
        if (latency.encode_us < 0 || latency.sample_time_us <= 0 ||
            now_us - latency.sample_time_us >= 2'000'000) continue;
        // DEBUG_VECT OHD_LAT: x = capture buffer age, y = dequeue to first
        // encoder output, z = first encoder output to transport dispatch.
        // Values are in microseconds. Negative values are unavailable.
        if (latency.frame_start_capture_us >= 0) {
          constexpr char frame_start_name[10] = "OHD_SOF";
          MavlinkMessage measured{};
          mavlink_msg_debug_vect_pack(m_sys_id, component_id, &measured.m,
                                      frame_start_name, latency.sample_time_us,
                                      latency.frame_start_capture_us,
                                      latency.encode_us, latency.handoff_us);
          ret.push_back(measured);
        }
        constexpr char name[10] = "OHD_LAT";
        mavlink_message_t message{};
        mavlink_msg_debug_vect_pack(m_sys_id, component_id, &message, name,
                                    latency.sample_time_us, latency.capture_us,
                                    latency.encode_us, latency.handoff_us);
        ret.push_back(MavlinkMessage{message});
      }
    }
  }
  return ret;
}

void OHDMainComponent::process_command_self(
    const mavlink_command_long_t& command, int source_sys_id,
    int source_comp_id, std::vector<MavlinkMessage>& message_buffer) {
  assert(command.target_system == m_sys_id);
  assert(command.target_component == m_comp_id);
  m_console->debug("Got MAVLINK_MSG_ID_COMMAND_LONG: {} {}", command.command,
                   static_cast<uint32_t>(command.param1));
  const auto handle_storage_action =
      [this, source_sys_id, source_comp_id, &message_buffer](
          const uint16_t command_id, const uint8_t storage_id,
          const std::string& action) {
        if (m_storage_format_running) {
          const bool same_sender =
              m_storage_format_owner_sys_id == source_sys_id &&
              m_storage_format_owner_comp_id == source_comp_id &&
              m_storage_action_command_id == command_id &&
              m_storage_action_id == storage_id &&
              m_storage_action_name == action;
          message_buffer.push_back(ack_command_result(
              source_sys_id, source_comp_id, command_id,
              same_sender ? MAV_RESULT_IN_PROGRESS
                          : MAV_RESULT_TEMPORARILY_REJECTED,
              same_sender ? 10 : 255));
        } else if (m_storage_format_completed &&
                   m_storage_format_owner_sys_id == source_sys_id &&
                   m_storage_format_owner_comp_id == source_comp_id &&
                   m_storage_action_command_id == command_id &&
                   m_storage_action_id == storage_id &&
                   m_storage_action_name == action &&
                   std::chrono::steady_clock::now() -
                           m_storage_format_completed_at <
                       std::chrono::seconds(30)) {
          message_buffer.push_back(ack_command_result(
              source_sys_id, source_comp_id, command_id,
              m_storage_format_result));
        } else {
          message_buffer.push_back(ack_command_result(
              source_sys_id, source_comp_id, command_id,
              MAV_RESULT_IN_PROGRESS, 0));
          start_storage_action(source_sys_id, source_comp_id, command_id,
                               storage_id, action);
        }
      };
  const auto air_recording_enabled = []() {
    const auto camera0 =
        openhd::LinkActionHandler::instance().get_cam_info(0);
    const auto camera1 =
        openhd::LinkActionHandler::instance().get_cam_info(1);
    return camera0.air_recording_active != 0 ||
           camera1.air_recording_active != 0;
  };
  if (command.command == MAV_CMD_PREFLIGHT_STORAGE) {
    // Only the targeted companion receives this command; never forward a reset
    // to the flight controller. Reject other MAVLink storage operations.
    uint8_t result = MAV_RESULT_DENIED;
    if (command.param1 == 2 && command.param2 == 0 && command.param3 == 0 &&
        command.param4 == 0 && command.param5 == 0 && command.param6 == 0 && command.param7 == 0 &&
        !openhd::ArmingStateHelper::instance().is_currently_armed() && !m_storage_format_running) {
      if (m_settings_reset_scheduled) {
        result = MAV_RESULT_ACCEPTED; // Retransmission after a lost ACK.
      } else {
        const auto response = openhd::request_sysutil_json(
            {{"type", "sysutil.settings.update"}, {"reset_defaults", true},
             {"run_mode", RUNS_ON_AIR ? "air" : "ground"}},
            std::chrono::milliseconds(500));
        if (!response) result = MAV_RESULT_FAILED;
        else if (!response->value("ok", false)) result = MAV_RESULT_FAILED;
        else if (!response->value("reset_defaults_applied", false)) result = MAV_RESULT_UNSUPPORTED;
        else {
          m_settings_reset_scheduled = true;
          result = MAV_RESULT_ACCEPTED;
          // Existing startup reset removes persistent interface/telemetry/video
          // settings before constructing modules. Allow the ACK to leave first.
          openhd::reboot::handle_power_command_async(std::chrono::seconds(2), false);
        }
      }
    }
    message_buffer.push_back(ack_command_result(source_sys_id, source_comp_id, command.command, result));
  } else if (command.command == MAV_CMD_PREFLIGHT_REBOOT_SHUTDOWN) {
    // https://mavlink.io/en/messages/common.html#MAV_CMD_PREFLIGHT_REBOOT_SHUTDOWN
    m_console->debug("Got shutdown command");
    // we are a companion computer, so we use param2 to get the actual action
    const auto action_for_companion = command.param2;
    if (action_for_companion > 0) {
      message_buffer.push_back(
          ack_command(source_sys_id, source_comp_id, command.command));
      const bool shutdownOnly = action_for_companion == 2;
      openhd::reboot::handle_power_command_async(std::chrono::seconds(1),
                                                 shutdownOnly);
    }
    // dirty, we don't have a custom message for that yet
    if (command.param3 == 1) {
      message_buffer.push_back(
          ack_command(source_sys_id, source_comp_id, command.command));
      m_console->debug("Unimplemented");
    }

  } else if (command.command == MAV_CMD_REQUEST_MESSAGE) {
    const auto requested_message_id = static_cast<uint32_t>(command.param1);
    m_console->debug("Someone requested a specific message: {}",
                     requested_message_id);
    if (requested_message_id == MAVLINK_MSG_ID_OPENHD_VERSION_MESSAGE) {
      m_console->info("Sent OpenHD version");
      message_buffer.push_back(generate_ohd_version());
    } else if (requested_message_id ==
               MAVLINK_MSG_ID_OPENHD_WIFBROADCAST_SUPPORTED_CHANNELS) {
      m_console->debug("Supported channels requested");
      if (openhd::LinkActionHandler::instance().wb_get_supported_channels !=
          nullptr) {
        auto channels =
            openhd::LinkActionHandler::instance().wb_get_supported_channels();
        message_buffer.push_back(
            openhd::LinkStatisticsHelper::
                generate_msg_openhd_wifibroadcast_supported_channels(
                    m_sys_id, m_comp_id, channels));
        m_console->info("Sent supported channels");
      } else {
        m_console->warn("Cannot get channels from wb (no handler");
      }
    } else if (requested_message_id == MAVLINK_MSG_ID_STORAGE_INFORMATION &&
               RUNS_ON_AIR) {
      const auto storage = generate_storage_information();
      OHDUtil::vec_append(message_buffer, storage);
      message_buffer.push_back(
          ack_command(source_sys_id, source_comp_id, command.command));
    } else {
      m_console->info("Message {} request not supported", requested_message_id);
    }
  } else if (command.command == MAV_CMD_STORAGE_FORMAT) {
    if (!RUNS_ON_AIR) {
      message_buffer.push_back(ack_command_result(
          source_sys_id, source_comp_id, command.command,
          MAV_RESULT_UNSUPPORTED));
    } else if (air_recording_enabled()) {
      m_console->warn("Refusing storage format while Air recording is enabled");
      message_buffer.push_back(ack_command_result(
          source_sys_id, source_comp_id, command.command,
          MAV_RESULT_TEMPORARILY_REJECTED));
    } else if (static_cast<int>(command.param1) < 1 ||
               static_cast<int>(command.param1) > 254 ||
               static_cast<int>(command.param2) != 1) {
      message_buffer.push_back(ack_command_result(
          source_sys_id, source_comp_id, command.command, MAV_RESULT_DENIED));
    } else {
      handle_storage_action(command.command,
                            static_cast<uint8_t>(command.param1), "format");
    }
  } else if (command.command == MAV_CMD_OPENHD_STORAGE_MANAGE) {
    if (!RUNS_ON_AIR) {
      message_buffer.push_back(ack_command_result(
          source_sys_id, source_comp_id, command.command,
          MAV_RESULT_UNSUPPORTED));
    } else {
      const int action = static_cast<int>(command.param1);
      const int storage_id = static_cast<int>(command.param2);
      if (action == 1) {
        OHDUtil::vec_append(message_buffer, generate_storage_information());
        message_buffer.push_back(
            ack_command(source_sys_id, source_comp_id, command.command));
      } else if (air_recording_enabled()) {
        m_console->warn(
            "Refusing storage action {} while Air recording is enabled",
            action);
        message_buffer.push_back(ack_command_result(
            source_sys_id, source_comp_id, command.command,
            MAV_RESULT_TEMPORARILY_REJECTED));
      } else if ((action >= 2 && action <= 6) &&
                 storage_id >= 1 &&
                 storage_id <= 254 &&
                 static_cast<int>(command.param3) == 1) {
        const char* storage_action = action == 2   ? "repartition"
                                     : action == 3 ? "mount"
                                     : action == 4 ? "migrate"
                                     : action == 5 ? "create"
                                                   : "resize";
        handle_storage_action(command.command,
                              static_cast<uint8_t>(storage_id),
                              storage_action);
      } else {
        message_buffer.push_back(ack_command_result(
            source_sys_id, source_comp_id, command.command,
            MAV_RESULT_DENIED));
      }
    }
  } else if (command.command == MAV_CMD_OPENHD_INITIATE_CHANNEL_SEARCH) {
    if (RUNS_ON_AIR) {
      m_console->debug("Scan channels is only a feature for ground unit");
      return;
    } else {
      const auto channels_to_scan = static_cast<uint32_t>(command.param1);
      const auto channel_widths_mask =
          parse_scan_channel_widths_param(command.param2);
      m_console->debug("MAV_CMD_OPENHD_INITIATE_CHANNEL_SEARCH {}",
                       channels_to_scan);
      bool success = false;
      if ((channels_to_scan == 0 || channels_to_scan == 1 ||
           channels_to_scan == 2) &&
          (command.param3 == 0.0f || command.param3 == 1.0f)) {
        if (openhd::LinkActionHandler::instance().wb_cmd_scan_channels) {
          openhd::LinkActionHandler::ScanChannelsParam scanChannelsParam{};
          scanChannelsParam.channels_to_scan = channels_to_scan;
          scanChannelsParam.channel_widths_mask = channel_widths_mask;
          if (command.param2 == 10.0f || command.param2 == 20.0f ||
              command.param2 == 40.0f) {
            scanChannelsParam.required_air_width_mhz = static_cast<int>(command.param2);
          }
          scanChannelsParam.use_nexmon = command.param3 == 1.0f;
          success = openhd::LinkActionHandler::instance().wb_cmd_scan_channels(
              scanChannelsParam);
        }
        m_console->debug("MAV_CMD_OPENHD_INITIATE_CHANNEL_SEARCH result: {}",
                         success);
      }
      message_buffer.push_back(
          ack_command(source_sys_id, source_comp_id, command.command, success));
    }
  } else if (command.command == MAV_CMD_OPENHD_INITIATE_CHANNEL_ANALYZE) {
    const auto callback=openhd::LinkActionHandler::instance().wb_cmd_analyze_channels;
    const bool valid=std::isfinite(command.param1) && command.param1>=0 && command.param1<=2 && std::floor(command.param1)==command.param1;
    // param2: 0 quick (legacy default), 1 medium, 2 detailed.
    const bool valid_profile=std::isfinite(command.param2) && command.param2>=0 && command.param2<=2 && std::floor(command.param2)==command.param2;
    const int channels_to_scan=valid ? static_cast<int>(command.param1) : -1;
    const int scan_profile=valid_profile ? static_cast<int>(command.param2) : -1;
    const bool success=valid && valid_profile && callback && callback(channels_to_scan, scan_profile);
    message_buffer.push_back(ack_command(source_sys_id,source_comp_id,command.command,success));
  } else {
    m_console->debug("Unknown command {}", command.command);
  }
}

std::vector<MavlinkMessage> OHDMainComponent::perform_time_synchronisation() {
  if (RUNS_ON_AIR) {
    // We only ever ask the air for a timesync
    return {};
  }
  const auto elapsed =
      std::chrono::steady_clock::now() - m_last_timesync_request;
  if (elapsed > std::chrono::milliseconds(1000)) {
    mavlink_timesync_t timesync{};
    timesync.target_system = OHD_SYS_ID_AIR;
    timesync.target_component = MAV_COMP_ID_ONBOARD_COMPUTER;
    timesync.tc1 = 0;
    timesync.ts1 = get_time_microseconds() * 1000;
    m_last_timesync_out_ns.store(timesync.ts1);
    MavlinkMessage msg;
    mavlink_msg_timesync_encode(m_sys_id, m_comp_id, &msg.m, &timesync);
    m_last_timesync_request = std::chrono::steady_clock::now();
    m_console->debug("Sending timesync");
    return {msg};
  }
  return {};
}

void OHDMainComponent::handle_timesync_response_self(
    const mavlink_timesync_t& tsync) {
  auto echoed = tsync.ts1;
  if (echoed <= 0 ||
      !m_last_timesync_out_ns.compare_exchange_strong(echoed, 0)) return;
  openhd::wb_latency::ReceiverTiming::instance().clock_response(
      tsync.ts1 / 1000, tsync.tc1 / 1000, get_time_microseconds());
}
