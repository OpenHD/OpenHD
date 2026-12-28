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

#ifndef OPENHD_OPENHD_OHD_COMMON_OPENHD_ACTION_HANDLER_HPP_
#define OPENHD_OPENHD_OHD_COMMON_OPENHD_ACTION_HANDLER_HPP_

#include "openhd_bandwidth_allocation.hpp"
#include "openhd_transport_bitrate.hpp"
#include <atomic>
#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <utility>

#include "openhd_link_statistics.hpp"
#include "openhd_spdlog.h"
#include "openhd_telemetry_recorder.h"
#include "openhd_util.h"

// This class exists to handle the rare case(s) when one openhd module needs to
// talk to another. For example, the wb link (ohd_interface) might request a
// lower encoder bitrate (ohd_video) Since we do not have any code dependencies
// between the subbmodules directly (other than that they all depend on
// ohd_common) we solve this issue by exposing action handlers as singletons
// here.
namespace openhd {

// In a few places inside openhd we need to react to changes on the FC arming
// state. Here one can register / unregister a cb that is called whenever the
// arming state changes The default arming state is disarmed
class ArmingStateHelper {
 public:
  ArmingStateHelper() = default;
  ArmingStateHelper(const ArmingStateHelper&) = delete;
  ArmingStateHelper(const ArmingStateHelper&&) = delete;
  static ArmingStateHelper& instance();
  typedef std::function<void(const bool armed)> STATE_CHANGED_CB;
  /**
   * Register a listener that is called reliably whenever the arming state
   * changes (disarm, arm, disarm,... for example)
   * @param tag needs to be a unique tag (per all submodules)
   */
  // With notify_current, deliver the current state before any later changes.
  // Callbacks must not register/unregister listeners or update arming state.
  void register_listener(const std::string& tag, STATE_CHANGED_CB cb,
                         bool notify_current = false);
  /**
   * Unregister a previously registered cb.
   */
  void unregister_listener(const std::string& tag);
  // For fetching the arming state in a manner where a deterministic arm /
  // disarm pattern is not needed
  bool is_currently_armed() { return m_is_armed; }
  void update_arming_state_if_changed(bool armed);

 private:
  std::atomic_bool m_is_armed = false;
  // Serialize listener lifetime, initial notification and state transitions.
  std::mutex m_state_mutex;
  std::map<std::string, STATE_CHANGED_CB> m_cbs;
  std::shared_ptr<spdlog::logger> m_console =
      openhd::log::create_or_get("ArmingStateHelper");
};

// In (only one) place right now we need to react to changes on the RC channels
// the FC reports
class FCRcChannelsHelper {
 public:
  FCRcChannelsHelper() = default;
  FCRcChannelsHelper(const FCRcChannelsHelper&) = delete;
  FCRcChannelsHelper(const FCRcChannelsHelper&&) = delete;
  static FCRcChannelsHelper& instance();
  typedef std::function<void(const std::array<int, 18>& rc_channels)>
      ACTION_ON_ANY_RC_CHANNEL_CB;
  // called every time a rc channel value(s) mavlink packet is received from the
  // FC (regardless if there was an actual change on any of the channels or not)
  // Works well on Ardupilot, which broadcasts the proper telem message by
  // default
  void update_rc_channels(const std::array<int, 18>& rc_channels);
  void action_on_any_rc_channel_register(ACTION_ON_ANY_RC_CHANNEL_CB cb);

 private:
  std::shared_ptr<ACTION_ON_ANY_RC_CHANNEL_CB> m_action_rc_channel = nullptr;
};

class LinkActionHandler {
 public:
  LinkActionHandler() = default;

  // One snapshot, shared by the MAVLink receiver and the radio stats thread.
  // The Lite+ reports its video TX width twice per second. Expire it on loss.
  void report_ascent_width(uint32_t now_ms, int mhz) {
    const int gear = mhz == 40 ? 5 : mhz == 20 ? 4 : mhz == 10 ? 3 : mhz == 5 ? 2 : 0;
    m_ascent_width.store((uint64_t(now_ms) << 8) | gear);
  }
  int ascent_width(uint32_t now_ms) const {
    const auto sample = m_ascent_width.load();
    const int gear = sample & 255;
    return gear && now_ms - uint32_t(sample >> 8) < 1600 ? gear : -1;
  }
 private:
  std::atomic<uint64_t> m_ascent_width{0};
 public:
  LinkActionHandler(const LinkActionHandler&) = delete;
  LinkActionHandler(const LinkActionHandler&&) = delete;
  static LinkActionHandler& instance();

  // Capability and one-shot requests cross the telemetry/video thread boundary.
  std::atomic<unsigned> camera_autofocus_mask{0};
  std::array<std::atomic<unsigned>, 2> camera_autofocus_revision{};
  bool request_camera_autofocus(unsigned index) {
    if (index >= camera_autofocus_revision.size() ||
        !(camera_autofocus_mask.load() & (1u << index))) return false;
    ++camera_autofocus_revision[index];
    return true;
  }

 public:
  enum PrimaryLinkType : int {
    PRIMARY_LINK_NONE = 0,
    PRIMARY_LINK_WIFIBROADCAST = 1,
    PRIMARY_LINK_ETHERNET = 2,
    PRIMARY_LINK_MICROHARD = 3,
    PRIMARY_LINK_ARTOSYN = 4,
    PRIMARY_LINK_LTE = 5,
    PRIMARY_LINK_WAVE = 6,
  };
  void set_primary_link_type(PrimaryLinkType type) {
    m_primary_link_type = static_cast<int>(type);
  }
  int get_primary_link_type() const { return m_primary_link_type.load(); }

 public:
  // Link bitrate change request
  struct LinkBitrateInformation {
    int recommended_encoder_bitrate_kbits;
    // Capacity-driven recommendations must not overwrite BITRATE_MBITS. That
    // setting remains the user-selected manual bitrate. Automatic allocation
    // may exceed it while respecting the encoder's capability limit.
    bool is_link_capacity_limit = false;
    openhd::bandwidth::Transport transport = openhd::bandwidth::Transport::Unknown;
    bool dynamic_enabled = true;
    bool automatic_allocation = false;
    int primary_queue_cap_kbits = 0;
  };
  typedef std::function<void(LinkBitrateInformation link_bitrate_info)>
      ACTION_REQUEST_BITRATE_CHANGE;
  static std::string link_bitrate_info_to_string(
      const LinkBitrateInformation& lb) {
    std::stringstream ss;
    ss << "[recommended_encoder_bitrate:";
    ss << lb.recommended_encoder_bitrate_kbits;
    ss << "kBit/s]";
    return ss.str();
  }
  // used by ohd_video
  void action_request_bitrate_change_register(
      const ACTION_REQUEST_BITRATE_CHANGE& cb) {
    std::lock_guard<std::mutex> lock(m_bitrate_callback_mutex);
    if (cb == nullptr) {
      m_action_request_bitrate_change = nullptr;
      return;
    }
    m_action_request_bitrate_change =
        std::make_shared<ACTION_REQUEST_BITRATE_CHANGE>(cb);
  }
  // called by ohd_interface / wb
  void action_request_bitrate_change_handle(
      LinkBitrateInformation link_bitrate_info) {
    if (link_bitrate_info.transport != openhd::bandwidth::Transport::Unknown) {
      std::lock_guard<std::mutex> lock(m_bitrate_router_mutex);
      const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
      link_bitrate_info.recommended_encoder_bitrate_kbits = m_relay_constraint.constrain(link_bitrate_info.recommended_encoder_bitrate_kbits, now);
      const auto selected = m_bitrate_router.update(link_bitrate_info.transport,
          link_bitrate_info.recommended_encoder_bitrate_kbits,
          link_bitrate_info.primary_queue_cap_kbits);
      if (!selected) return;
      link_bitrate_info.primary_queue_cap_kbits = selected->primary_queue_cap_kbits;
      link_bitrate_info.transport = selected->transport;
      link_bitrate_info.recommended_encoder_bitrate_kbits = selected->kbits;
    }
    // openhd::log::get_default()->debug("action_request_bitrate_change_handle
    // {}", link_bitrate_info_to_string(link_bitrate_info));
    std::lock_guard<std::mutex> callback_lock(m_bitrate_callback_mutex);
    auto tmp = m_action_request_bitrate_change;
    if (tmp) {
      auto& cb = *tmp;
      // The cb will update setting the global atomic value for cam1 / cam2
      // accordingly
      cb(link_bitrate_info);
    }
  }

  void set_bitrate_transport_routed(const std::string& name, bool enabled) {
    std::lock_guard<std::mutex> lock(m_bitrate_router_mutex);
    m_bitrate_router.routed(openhd::bandwidth::transport_for(name), enabled);
  }
  std::function<bool()> wb_legacy_auto_bitrate;
  std::function<void(bool)> wb_sync_auto_bitrate;
  bool video_auto_bitrate_enabled() const { return m_video_auto_bitrate.load(); }
  void register_auto_bitrate_setting(std::function<void(bool)> cb) {
    std::lock_guard<std::mutex> lock(m_auto_bitrate_mutex);
    m_auto_bitrate_setting = std::move(cb);
  }
  void set_video_auto_bitrate(bool enabled) {
    std::lock_guard<std::mutex> lock(m_auto_bitrate_mutex);
    m_video_auto_bitrate = enabled;
    if (m_auto_bitrate_setting) m_auto_bitrate_setting(enabled);
  }
  void receive_relay_bitrate_budget(int kbits) {
    std::lock_guard<std::mutex> lock(m_bitrate_router_mutex);
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    m_relay_constraint.update(kbits, now);
  }
  void register_relay_bitrate_report(std::function<void(int)> cb) {
    std::lock_guard<std::mutex> lock(m_relay_report_mutex);
    m_relay_report = std::move(cb);
  }
  void report_relay_bitrate_budget(int kbits) {
    std::lock_guard<std::mutex> lock(m_relay_report_mutex);
    if (m_relay_report) m_relay_report(kbits);
  }
 private:
  std::mutex m_bitrate_router_mutex;
  std::mutex m_bitrate_callback_mutex;
  openhd::bandwidth::BudgetRouter m_bitrate_router;
  openhd::bandwidth::RelayConstraint m_relay_constraint;
  std::mutex m_relay_report_mutex;
  std::function<void(int)> m_relay_report;
  std::mutex m_auto_bitrate_mutex;
  std::function<void(bool)> m_auto_bitrate_setting;
  std::atomic_bool m_video_auto_bitrate{true};
 public:
  // checking both 2G and 5G channels takes really long, but in rare cases might
  // be wanted by the user checking both 20Mhz and 40Mhz (instead of only either
  // of them both) also duplicates the scan time
  struct ScanChannelsParam {
    uint32_t channels_to_scan = 0;
    // Bitmask of channel widths to scan for (5/10/20/40/80).
    // Use scan_channel_width_bit(width_mhz) to construct.
    uint32_t channel_widths_mask = 0;
    // A literal 10, 20 or 40 MHz request must match Air's advertised width.
    // Legacy requests may discover Air on any supported width.
    int required_air_width_mhz = 0;

    bool accepts_air_width(int width_mhz) const {
      return (width_mhz == 10 || width_mhz == 20 || width_mhz == 40) &&
             (required_air_width_mhz == 0 || width_mhz == required_air_width_mhz);
    }

    // COMMAND_LONG param3: 0 = primary radio, 1 = passive Nexmon scout.
    bool use_nexmon = false;
  };
  std::function<bool(ScanChannelsParam)> wb_cmd_scan_channels = nullptr;

  static constexpr uint32_t scan_channel_width_bit(int width_mhz) {
    switch (width_mhz) {
      case 5:
        return 1u << 4;
      case 10:
        return 1u << 0;
      case 20:
        return 1u << 1;
      case 40:
        return 1u << 2;
      case 80:
        return 1u << 3;
      default:
        return 0;
    }
  }

 public:
  // Cleanup, set all lambdas that handle things to nullptr
  void disable_all_callables() {
    action_request_bitrate_change_register(nullptr);
    wb_cmd_scan_channels = nullptr;
    wb_cmd_analyze_channels = nullptr;
    wb_cmd_apply_radio_settings = nullptr;
    wb_get_supported_channels = nullptr;
  }

 private:
  // By using shared_ptr to wrap the stored the cb we are semi thread-safe
  std::shared_ptr<ACTION_REQUEST_BITRATE_CHANGE>
      m_action_request_bitrate_change = nullptr;
  std::shared_ptr<openhd::link_statistics::STATS_CALLBACK>
      m_link_statistics_callback = nullptr;

 public:
  // Camera stats / info that is broadcast in regular intervals
  // Set by the camera streaming implementation - read by OHDMainComponent
  // (mavlink broadcast) Simple read - write pattern (mutex is a bit overkill,
  // but we don't have atomic struct)
  struct CamLatency {
    int32_t capture_us = -1;
    int32_t frame_start_capture_us = -1;
    int32_t encode_us = -1;
    int32_t handoff_us = -1;
    int64_t sample_time_us = 0;
  };
  struct CamInfo {
    bool active = false;  // Do not send stats for a non-active camera
    uint8_t cam_index = 0;
    uint8_t cam_type = 0;
    uint8_t cam_status = 0;
    uint8_t air_recording_active = 0;
    uint8_t encoding_format = 0;
    // Configured/requested encoder bitrate broadcast to QOpenHD.
    uint16_t encoding_bitrate_kbits = 0;
    // Internal target/requested bitrate used for recommended bitrate stats.
    uint16_t target_bitrate_kbits = 0;
    uint8_t encoding_keyframe_interval = 0;
    uint16_t stream_w = 0;
    uint16_t stream_h = 0;
    // Configured/requested stream FPS broadcast to QOpenHD.
    uint16_t stream_fps = 0;
    // Encoder-side measured values.
    uint32_t measured_bitrate_bps = 0;
    uint16_t measured_fps = 0;
    uint8_t supports_variable_bitrate = 0;
    uint8_t qp_max = 0;
    uint8_t qp_min = 0;
    CamLatency latency;
  };
  void set_cam_info(uint8_t cam_index, CamInfo camInfo) {
    if (cam_index == 0) {
      std::lock_guard<std::mutex> lock(m_cam_info_cam1_mutex);
      m_cam_info_cam1 = camInfo;
    } else {
      std::lock_guard<std::mutex> lock(m_cam_info_cam2_mutex);
      m_cam_info_cam2 = camInfo;
    }
  }
  void set_cam_info_bitrate(uint8_t cam_index, uint16_t bitrate_kbits) {
    if (cam_index == 0) {
      std::lock_guard<std::mutex> lock(m_cam_info_cam1_mutex);
      m_cam_info_cam1.encoding_bitrate_kbits = bitrate_kbits;
      m_cam_info_cam1.target_bitrate_kbits = bitrate_kbits;
    } else {
      std::lock_guard<std::mutex> lock(m_cam_info_cam2_mutex);
      m_cam_info_cam2.encoding_bitrate_kbits = bitrate_kbits;
      m_cam_info_cam2.target_bitrate_kbits = bitrate_kbits;
    }
  }
  void set_cam_info_perf(uint8_t cam_index, uint32_t bitrate_bps,
                         uint16_t fps) {
    set_cam_info_perf(cam_index, bitrate_bps, fps, CamLatency{});
  }
  void set_cam_info_perf(uint8_t cam_index, uint32_t bitrate_bps,
                         uint16_t fps, CamLatency latency) {
    if (cam_index == 0) {
      std::lock_guard<std::mutex> lock(m_cam_info_cam1_mutex);
      m_cam_info_cam1.measured_bitrate_bps = bitrate_bps;
      m_cam_info_cam1.measured_fps = fps;
      m_cam_info_cam1.latency = latency;
    } else {
      std::lock_guard<std::mutex> lock(m_cam_info_cam2_mutex);
      m_cam_info_cam2.measured_bitrate_bps = bitrate_bps;
      m_cam_info_cam2.measured_fps = fps;
      m_cam_info_cam2.latency = latency;
    }
  }
  void set_cam_info_recording_active(uint8_t cam_index, bool active) {
    if (cam_index == 0) {
      std::lock_guard<std::mutex> lock(m_cam_info_cam1_mutex);
      m_cam_info_cam1.air_recording_active = active ? 1 : 0;
    } else {
      std::lock_guard<std::mutex> lock(m_cam_info_cam2_mutex);
      m_cam_info_cam2.air_recording_active = active ? 1 : 0;
    }
  }
  void set_cam_info_supports_variable_bitrate(uint8_t cam_index,
                                              bool supports_variable_bitrate) {
    if (cam_index == 0) {
      std::lock_guard<std::mutex> lock(m_cam_info_cam1_mutex);
      m_cam_info_cam1.supports_variable_bitrate =
          supports_variable_bitrate ? 1 : 0;
    } else {
      std::lock_guard<std::mutex> lock(m_cam_info_cam2_mutex);
      m_cam_info_cam2.supports_variable_bitrate =
          supports_variable_bitrate ? 1 : 0;
    }
  }
  void set_cam_info_status(uint8_t cam_index, uint8_t status) {
    if (cam_index == 0) {
      std::lock_guard<std::mutex> lock(m_cam_info_cam1_mutex);
      m_cam_info_cam1.cam_status = status;
    } else {
      std::lock_guard<std::mutex> lock(m_cam_info_cam2_mutex);
      m_cam_info_cam2.cam_status = status;
    }
  }
  void set_cam_info_type(uint8_t cam_index, uint8_t type) {
    if (cam_index == 0) {
      std::lock_guard<std::mutex> lock(m_cam_info_cam1_mutex);
      m_cam_info_cam1.cam_type = type;
    } else {
      std::lock_guard<std::mutex> lock(m_cam_info_cam2_mutex);
      m_cam_info_cam2.cam_type = type;
    }
  }
  CamInfo get_cam_info(int cam_index) {
    if (cam_index == 0) {
      std::lock_guard<std::mutex> lock(m_cam_info_cam1_mutex);
      return m_cam_info_cam1;
    }
    std::lock_guard<std::mutex> lock(m_cam_info_cam2_mutex);
    return m_cam_info_cam2;
  }

 private:
  std::atomic<int> m_primary_link_type{PRIMARY_LINK_NONE};
  CamInfo m_cam_info_cam1{};
  CamInfo m_cam_info_cam2{};
  std::mutex m_cam_info_cam1_mutex;
  std::mutex m_cam_info_cam2_mutex;
  // LINK STATISTICS
  // Written by wb_link, published via mavlink by telemetry OHDMainComponent
 private:
  std::mutex m_last_link_stats_mutex;
  openhd::link_statistics::StatsAirGround m_last_link_stats{};
  std::chrono::steady_clock::time_point m_last_link_stats_time{};

 public:
  void update_link_stats(openhd::link_statistics::StatsAirGround stats) {
    {
      std::lock_guard<std::mutex> guard(m_last_link_stats_mutex);
      m_last_link_stats = stats;
      m_last_link_stats_time = std::chrono::steady_clock::now();
    }
    if (stats.ready) {
      openhd::TelemetryRecorder::instance().record(stats);
    }
  }
  openhd::link_statistics::StatsAirGround get_link_stats() {
    std::lock_guard<std::mutex> guard(m_last_link_stats_mutex);
    return m_last_link_stats;
  }
  int64_t get_link_stats_age_ms() {
    std::lock_guard<std::mutex> guard(m_last_link_stats_mutex);
    if (m_last_link_stats_time == std::chrono::steady_clock::time_point{}) return -1;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - m_last_link_stats_time).count();
  }
  // Sample only on the control thread; do not put indicator I/O in packet paths.
  openhd::link_statistics::StatsAirGround get_fresh_indicator_stats() {
    std::lock_guard<std::mutex> guard(m_last_link_stats_mutex);
    auto stats = m_last_link_stats;
    if (std::chrono::steady_clock::now() - m_last_link_stats_time > std::chrono::seconds(5))
      stats.ready = false;
    return stats;
  }

 public:
  std::function<std::vector<uint16_t>()> wb_get_supported_channels = nullptr;
  // Analysis profile: 0 quick, 1 medium (2x), 2 detailed (two medium sweeps).
  std::function<bool(int, int)> wb_cmd_analyze_channels = nullptr;
  struct RadioSettingsParam {
    bool enable_rc_openhd_control = false;
    uint8_t mcs_via_rc_channel = 0;
    uint8_t bw_via_rc_channel = 0;
    uint8_t tx_mode_via_rc_channel = 0;
  };
  std::function<bool(RadioSettingsParam)> wb_cmd_apply_radio_settings = nullptr;

 public:
  std::atomic<int> scan_channels_air_unit_progress = -1;

 public:
  struct AnalyzeChannelsResult {
    std::array<uint16_t, 30> channels_mhz{0};
    std::array<uint16_t, 30> foreign_packets{0};
    bool rf_sampled_busy = false;
    uint32_t rf_batch_id = 0;
    uint16_t rf_page_offset = 0, rf_total_channels = 0;
    std::array<uint16_t, 30> rf_busy_centipercent{0};
    bool devourer_survey = false;
    std::array<uint16_t, 30> survey_metrics{0};
    int8_t progress;
  };
  void reset_analyze_results() {
    std::lock_guard<std::mutex> guard(m_scan_results_mutex);
    m_scan_results.clear();
    m_latest_analyze_results.clear();
    m_completed_analyze_results.clear();
    m_analyze_replays_remaining = 0;
  }
  void add_analyze_result(AnalyzeChannelsResult scan_result) {
    std::lock_guard<std::mutex> guard(m_scan_results_mutex);
    m_analyze_replays_remaining = 0;
    m_completed_analyze_results.clear();
    if (scan_result.rf_total_channels == 0) m_latest_analyze_results.clear();
    if (scan_result.rf_total_channels > 0) {
      if (!m_latest_analyze_results.empty() &&
          (m_latest_analyze_results.front().rf_batch_id != scan_result.rf_batch_id ||
           m_latest_analyze_results.front().devourer_survey != scan_result.devourer_survey ||
           m_latest_analyze_results.front().rf_sampled_busy != scan_result.rf_sampled_busy)) {
        m_latest_analyze_results.clear();
      }
      bool replaced = false;
      for (auto& page : m_latest_analyze_results) {
        if (page.rf_page_offset == scan_result.rf_page_offset) {
          page = scan_result;
          replaced = true;
          break;
        }
      }
      if (!replaced) m_latest_analyze_results.push_back(scan_result);
      // Each page is cumulative. Keep only its newest version until telemetry
      // drains the queue, rather than transmitting every intermediate copy.
      for (auto& pending : m_scan_results) {
        if (pending.rf_batch_id == scan_result.rf_batch_id &&
            pending.rf_page_offset == scan_result.rf_page_offset &&
            pending.devourer_survey == scan_result.devourer_survey &&
            pending.rf_sampled_busy == scan_result.rf_sampled_busy) {
          pending = scan_result;
          return;
        }
      }
    }
    m_scan_results.push_back(scan_result);
  }
  std::vector<AnalyzeChannelsResult> get_analyze_results() {
    std::lock_guard<std::mutex> guard(m_scan_results_mutex);
    if (m_scan_results.empty()) {
      if (m_analyze_replays_remaining > 0) {
        --m_analyze_replays_remaining;
        return m_completed_analyze_results;
      }
      return {};
    }
    auto ret = std::move(m_scan_results);
    m_scan_results.clear();
    size_t completed_channels = 0;
    bool complete = !m_latest_analyze_results.empty();
    for (const auto& page : m_latest_analyze_results) {
      complete = complete && page.progress == 100;
      for (const auto frequency : page.channels_mhz)
        if (frequency != 0) ++completed_channels;
    }
    if (complete && completed_channels == m_latest_analyze_results.front().rf_total_channels) {
      // Keep the whole completed batch, even if telemetry drained between
      // the producer's final pages. Repeat on two subsequent telemetry ticks.
      m_completed_analyze_results = m_latest_analyze_results;
      m_analyze_replays_remaining = 2;
    }
    return ret;
  }

 private:
  std::mutex m_scan_results_mutex;
  std::vector<AnalyzeChannelsResult> m_scan_results;
  std::vector<AnalyzeChannelsResult> m_completed_analyze_results;
  std::vector<AnalyzeChannelsResult> m_latest_analyze_results;
  int m_analyze_replays_remaining = 0;

 public:
  struct ScanChannelsProgress {
    uint16_t channel_mhz;
    uint8_t progress;
    uint8_t channel_width_mhz;
    bool success;
  };
  void add_scan_channels_progress(ScanChannelsProgress val) {
    std::lock_guard<std::mutex> guard(m_scan_channels_progress_mutex);
    m_scan_channels_progress.push_back(val);
  }
  std::vector<ScanChannelsProgress> get_scan_channels_progress() {
    std::lock_guard<std::mutex> guard(m_scan_channels_progress_mutex);
    auto ret = m_scan_channels_progress;
    m_scan_channels_progress.clear();
    return ret;
  }

 private:
  std::mutex m_scan_channels_progress_mutex;
  std::vector<ScanChannelsProgress> m_scan_channels_progress;

 public:
  // See mavlink for values
  std::atomic_uint8_t m_wifi_hotspot_state = 0;
  std::atomic_uint16_t m_wifi_hotspot_frequency = 0;
  std::atomic_uint8_t m_ethernet_hotspot_state = 0;
};

class TerminateHelper {
 public:
  static TerminateHelper& instance();
  void terminate_after(std::string tag, std::chrono::milliseconds delay);
  bool should_terminate();
  std::string terminate_reason();

 private:
  std::atomic_bool m_should_terminate = false;
  int64_t m_terminate_tp = 0;
  std::string m_terminate_reason;
};

}  // namespace openhd

#endif  // OPENHD_OPENHD_OHD_COMMON_OPENHD_ACTION_HANDLER_HPP_
