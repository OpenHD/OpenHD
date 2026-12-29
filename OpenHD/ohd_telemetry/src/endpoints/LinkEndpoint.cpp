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

#include "LinkEndpoint.h"

#include <utility>

#include "openhd_spdlog_include.h"

LinkEndpoint::LinkEndpoint(std::shared_ptr<OHDLink> link, std::string TAG)
    : MEndpoint(std::move(TAG)), m_link_handle(std::move(link)) {
  // assert(m_tx_rx_handle);
  if (!m_link_handle) {
    openhd::log::get_default()->warn(
        "LinkEndpoint-tx rx handle is missing (no telemetry connection between "
        "air and ground)");
  } else {
    auto cb = [this](std::shared_ptr<std::vector<uint8_t>> data) {
      MEndpoint::parseNewData(data->data(), data->size());
    };
    m_link_handle->register_on_receive_telemetry_data_cb(cb);
  }
}

LinkEndpoint::~LinkEndpoint() {
  if (m_link_handle) {
    m_link_handle->register_on_receive_telemetry_data_cb(nullptr);
  }
}

bool LinkEndpoint::sendMessagesImpl(const std::vector<MavlinkMessage>& messages) {
  if (!m_link_handle) return false;
  MavlinkPacketBuilder rc, telemetry;
  for (const auto& message : messages)
    (is_rc_message(message) ? rc : telemetry).append(message);

  const auto transmit = [this](MavlinkPacketBuilder& builder,
                                OHDLink::TelemetryPacketType type) {
    for (auto& batch : std::move(builder).finish()) {
      OHDLink::TelemetryTxPacket packet;
      packet.data = std::move(batch.aggregated_data);
      packet.n_injections = batch.recommended_n_retransmissions;
      packet.packet_type = type;
      std::lock_guard<std::mutex> guard(m_send_messages_mutex);
      m_link_handle->transmit_telemetry_data(packet);
    }
  };
  transmit(rc, OHDLink::TelemetryPacketType::RC);
  transmit(telemetry, OHDLink::TelemetryPacketType::Telemetry);
  return true;
}
