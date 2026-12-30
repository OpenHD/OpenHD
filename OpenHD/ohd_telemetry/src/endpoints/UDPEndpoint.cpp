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

#include "UDPEndpoint.h"
#include "openhd_external_device.h"

#include <cassert>
#include <utility>

#include "openhd_spdlog_include.h"

UDPEndpoint::UDPEndpoint(const std::string& TAG, int senderPort,
                         int receiverPort, std::string senderIp,
                         std::string receiverIp)
    : MEndpoint(TAG),
      SEND_PORT(senderPort),
      RECV_PORT(receiverPort),
      SENDER_IP(std::move(senderIp)),
      RECV_IP(std::move(receiverIp)) {
  m_console = openhd::log::create_or_get(TAG);
  assert(m_console);
  const auto cb = [this, parser = Parser{}, last = sockaddr_in{}](
                      const uint8_t* payload, std::size_t size,
                      const sockaddr_in& peer) mutable {
    char ip[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip))) return;
    auto& media = openhd::ExternalDeviceManager::instance().media();
    const std::string_view packet(reinterpret_cast<const char*>(payload), size);
    if (packet == "OHD-SUB 14550") {
      renew(ip);
      return;
    }
    if (media.request(ip, packet)) return;
    if (last.sin_addr.s_addr != peer.sin_addr.s_addr ||
        last.sin_port != peer.sin_port) {
      parser = {};
      last = peer;
    }
    if (parsePeerData(payload, static_cast<int>(size), parser)) {
      renew(ip);
      media.heartbeat(ip);
    }
  };
  m_receiver_sender =
      std::make_unique<openhd::UDPReceiver>(RECV_IP, RECV_PORT, cb);
  m_receiver_sender->runInBackground();
}

UDPEndpoint::~UDPEndpoint() { m_receiver_sender->stopBackground(); }

bool UDPEndpoint::sendMessagesImpl(
    const std::vector<MavlinkMessage>& messages) {
  auto message_buffers = aggregate_pack_messages(messages);
  const auto peers = destinations();
  for (const auto& message_buffer : message_buffers) {
    m_receiver_sender->forwardPacketViaUDP(
        SENDER_IP, SEND_PORT, message_buffer.aggregated_data->data(),
        message_buffer.aggregated_data->size());
    for (const auto& ip : peers.active) {
      m_receiver_sender->forwardPacketViaUDP(
          ip, SEND_PORT, message_buffer.aggregated_data->data(),
          message_buffer.aggregated_data->size());
    }
  }
  if (!peers.discovery.empty()) {
    // Pack separately. The normal datagram may aggregate other messages.
    for (const auto& msg : messages) {
      if (msg.m.msgid != MAVLINK_MSG_ID_HEARTBEAT ||
          msg.m.sysid != OHD_SYS_ID_GROUND) continue;
      const auto heartbeat = msg.pack();
      for (const auto& ip : peers.discovery)
        m_receiver_sender->forwardPacketViaUDP(ip, SEND_PORT, heartbeat.data(),
                                                heartbeat.size());
      break;
    }
  }
  return true;
}

void UDPEndpoint::addAnotherDestIpAddress(const std::string& ip, bool manual) {
  if (ip == SENDER_IP) return;
  std::lock_guard<std::mutex> lock(m_sender_mutex);
  auto& deadline = m_other_dest_ips[ip];
  if (manual) deadline = Clock::time_point::max();
}

void UDPEndpoint::removeAnotherDestIpAddress(const std::string& ip) {
  std::lock_guard<std::mutex> lock(m_sender_mutex);
  m_other_dest_ips.erase(ip);
}

void UDPEndpoint::renew(const std::string& ip) {
  std::lock_guard<std::mutex> lock(m_sender_mutex);
  const auto it = m_other_dest_ips.find(ip);
  if (it != m_other_dest_ips.end() && it->second != Clock::time_point::max())
    it->second = Clock::now() + openhd::MediaSubscriptions::lifetime;
}

UDPEndpoint::Destinations UDPEndpoint::destinations() {
  Destinations peers;
  std::lock_guard<std::mutex> lock(m_sender_mutex);
  if (!m_other_dest_ips.empty()) {
    const auto now = Clock::now();
    for (const auto& [ip, deadline] : m_other_dest_ips)
      (deadline > now ? peers.active : peers.discovery).push_back(ip);
  }
  return peers;
}
