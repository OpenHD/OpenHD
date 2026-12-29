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

#ifndef OPENHD_OPENHD_OHD_COMMON_OPENHD_LINK_STATISTICS_HPP_
#define OPENHD_OPENHD_OHD_COMMON_OPENHD_LINK_STATISTICS_HPP_

#include <cstdint>
#include <cstring>
#include <optional>
#include <sstream>
#include <string>

// In-process counters for independent transports. No MAVLink dependency.
namespace openhd::link_statistics {

struct LinkCounters {
    int32_t curr_tx_bps{};
    int32_t curr_rx_bps{};
    uint32_t count_tx_inj_error_hint{};
    uint32_t count_tx_dropped_packets{};
    int32_t dummy2{};
    int16_t curr_tx_pps{};
    int16_t curr_rx_pps{};
    int16_t curr_rx_big_gaps_counter{};
    uint16_t curr_tx_channel_mhz{};
    uint16_t curr_rate_kbits{};
    int16_t dummy1{};
    int8_t curr_rx_packet_loss_perc{};
    uint8_t curr_tx_channel_w_mhz{};
    uint8_t curr_tx_mcs_index{};
    uint8_t curr_n_rate_adjustments{};
    uint8_t bitfield{};
    uint8_t pollution_perc{};
    int8_t rx_snr_antenna1{};
    int8_t rx_snr_antenna2{};
    int8_t card_temperature{};
    int8_t dummy0{};
};
struct TelemetryCounters {
    int32_t curr_tx_bps{};
    int32_t curr_rx_bps{};
    int32_t dummy2{};
    int16_t curr_tx_pps{};
    int16_t curr_rx_pps{};
    int16_t curr_rx_packet_loss_perc{};
    int16_t dummy1{};
    int8_t dummy0{};

  [[nodiscard]] std::string to_string() const {
    std::stringstream ss;
    ss << "StatsTelemetry{";
    ss << "curr_tx_pps:" << curr_tx_pps << ",curr_rx_pps:" << curr_rx_pps
       << ",curr_tx_bps:" << curr_tx_bps << ", curr_rx_bps:" << curr_rx_bps;
    ss << ", curr_rx_packet_loss_perc" << curr_rx_packet_loss_perc;
    ss << "}";
    return ss.str();
  }
};
struct AirVideoCounters {
    int32_t curr_measured_encoder_bitrate{};
    int32_t curr_injected_bitrate{};
    int32_t curr_injected_pps{};
    int32_t curr_dropped_frames{};
    int32_t dummy2{};
    int16_t curr_recommended_bitrate{};
    int16_t curr_fec_percentage{};
    int16_t dummy1{};
    uint8_t link_index{};
    int8_t dummy0{};
};
struct GroundVideoCounters {
    int32_t curr_incoming_bitrate{};
    uint32_t count_blocks_total{};
    uint32_t count_blocks_lost{};
    uint32_t count_blocks_recovered{};
    uint32_t count_fragments_recovered{};
    int32_t dummy2{};
    int16_t dummy1{};
    uint8_t link_index{};
    int8_t dummy0{};
};
struct AdapterCounters {
    uint32_t count_p_received{};
    uint32_t count_p_injected{};
    int32_t dummy2{};
    int16_t tx_power_current{};
    int16_t tx_power_armed{};
    int16_t tx_power_disarmed{};
    int16_t dummy1{};
    uint8_t card_index{};
    uint8_t card_type{};
    uint8_t tx_active{};
    int8_t rx_rssi{};
    int8_t rx_rssi_1{};
    int8_t rx_rssi_2{};
    int8_t rx_noise_adapter{};
    int8_t rx_noise_antenna1{};
    int8_t rx_noise_antenna2{};
    int8_t rx_signal_quality_adapter{};
    int8_t rx_signal_quality_antenna1{};
    int8_t rx_signal_quality_antenna2{};
    int8_t curr_rx_packet_loss_perc{};
    uint8_t curr_status{};
    int8_t rx_snr_antenna1{};
    int8_t rx_snr_antenna2{};
    int8_t card_temperature{};
    int8_t dummy0{};

  bool active = false;
  uint8_t card_sub_type{};
};
// Stats per connected card
using StatsAllCards =
    std::array<AdapterCounters, 4>;

struct StatsAirGround {
  bool is_air = false;
  bool ready = false;
  // air and ground
  LinkCounters link_counters;
  TelemetryCounters telemetry;
  StatsAllCards cards;
  // for air
  std::vector<AirVideoCounters> video_air;
  // for ground
  std::vector<GroundVideoCounters> video_ground;
};

typedef std::function<void(StatsAirGround all_stats)> STATS_CALLBACK;

// Bit field for boolean only value(s)
struct LinkFlags {
  unsigned int stbc : 1;
  unsigned int lpdc : 1;
  unsigned int short_guard : 1;
  unsigned int curr_rx_last_packet_status_good : 1;
  // Set when this message is emitted by ArtosynLink.
  unsigned int artosyn_link_active : 1;
  // Set when link_counters dummy fields carry Artosyn debug metrics.
  unsigned int artosyn_debug_stats_present : 1;
  unsigned int unused : 2;
} __attribute__((packed));
static_assert(sizeof(LinkFlags) == 1);
static uint8_t write_monitor_link_bitfield(
    const LinkFlags& bitfield) {
  uint8_t ret;
  std::memcpy(&ret, (uint8_t*)&bitfield, 1);
  return ret;
}
static LinkFlags parse_monitor_link_bitfield(uint8_t bitfield) {
  LinkFlags ret{};
  std::memcpy((uint8_t*)&ret, &bitfield, 1);
  return ret;
}

using VALUE_BITRATE = uint16_t;
using VALUE_DELAY = uint16_t;
// User can change: BW, MCS, FREQUENCY, RESILIENCY_MODE
struct LinkStatusAir {
  uint8_t mcs_index;
  uint8_t bw_mhz;
  uint16_t frequency;
  uint8_t throttle;
  uint8_t resiliency_mode;
  // Video bitrate (before FEC, ...)
  VALUE_BITRATE video_bitrate;
  VALUE_DELAY cam0_tx_delay;
  uint8_t cam0_dropped_frames;
  VALUE_DELAY cam1_tx_delay;
  uint8_t cam1_dropped_frames;
  uint8_t rx_loss_percent;
};
struct LinkStatusGround {};

}  // namespace openhd::link_statistics
#endif  // OPENHD_OPENHD_OHD_COMMON_OPENHD_LINK_STATISTICS_HPP_
