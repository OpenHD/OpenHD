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

#ifndef OPENHD_OPENHD_UDP_H
#define OPENHD_OPENHD_UDP_H

#include "openhd_socket_platform.h"

#include <atomic>
#include <chrono>
#include <cstdint>

#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

//
// openhd UDP helpers
//
namespace openhd {
// Wrapper around an UDP port you can send data to
// opens port on construction, closes port on destruction
class UDPForwarder {
 public:
  explicit UDPForwarder(std::string client_addr1, int client_udp_port1);
  UDPForwarder(const UDPForwarder &) = delete;
  UDPForwarder &operator=(const UDPForwarder &) = delete;
  ~UDPForwarder();
  bool forwardPacketViaUDP(const uint8_t *packet, std::size_t packetSize,
                           bool nonblocking = false) const;

 private:
  struct sockaddr_in saddr {};
  net::Socket sockfd = net::invalid_socket;

 public:
  const std::string client_addr;
  const int client_udp_port;
};

/**
 * Similar to UDP forwarder, but allows forwarding the same data to 0 or more
 * IP::Port tuples
 */
class UDPMultiForwarder {
 public:
  explicit UDPMultiForwarder() = default;
  UDPMultiForwarder(const UDPMultiForwarder &) = delete;
  UDPMultiForwarder &operator=(const UDPMultiForwarder &) = delete;
  /**
   * Start forwarding data to another IP::Port tuple
   */
  void addForwarder(const std::string &client_addr, int client_udp_port);
  /**
   * Remove an already existing udp forwarding instance.
   * Do nothing if such an instance is not found.
   */
  void removeForwarder(const std::string &client_addr, int client_udp_port);
  /**
   * Forward data to all added IP::Port tuples via UDP
   */
  void forwardPacketViaUDP(const uint8_t *packet, std::size_t packetSize,
                           bool nonblocking = false);
  [[nodiscard]] const std::list<std::unique_ptr<UDPForwarder>> &getForwarders()
      const;

 private:
  // list of host::port tuples where we send the data to.
  std::list<std::unique_ptr<UDPForwarder>> udpForwarders;
  // modifying the list of forwarders must be thread-safe
  std::mutex udpForwardersLock;
};

// Open the specified port for udp receiving
// sets SO_REUSEADDR to true if possible
// Throws a runtime exception if opening or binding the socket fails.
static net::Socket openUdpSocketForReceiving(const std::string &address, int port);

// Set the reuse flag on the socket, so it doesn't care if there is a broken
// down process still on the socket or not.
static void setSocketReuse(net::Socket sockfd);

class UDPReceiver {
 public:
  typedef std::function<void(const uint8_t *payload,
                             const std::size_t payloadSize)>
      OUTPUT_DATA_CALLBACK;
  static constexpr const size_t UDP_PACKET_MAX_SIZE = 65507;
  /**
   * Receive data from socket and forward it via callback until stopLooping() is
   * called
   */
  explicit UDPReceiver(std::string client_addr, int client_udp_port,
                       OUTPUT_DATA_CALLBACK cb);
  using PeerCallback = std::function<void(const uint8_t*, std::size_t,
                                          const sockaddr_in&)>;
  UDPReceiver(std::string client_addr, int client_udp_port, PeerCallback cb);
  UDPReceiver(const UDPReceiver&) = delete;
  UDPReceiver& operator=(const UDPReceiver&) = delete;
  ~UDPReceiver();
  void loopUntilError();
  // Now this one is kinda special - for mavsdk we need to send messages from
  // the port we are listening on to a specific IP::PORT tuple (such that the
  // source address of the then received packet matches the address we are
  // listening on).
  void forwardPacketViaUDP(const std::string &destIp, int destPort,
                           const uint8_t *packet, std::size_t packetSize) const;
  void stopLooping();
  void runInBackground();
  void stopBackground();

 private:
  const PeerCallback mCb;
  std::atomic<bool> receiving{true};
  net::Socket mSocket = net::invalid_socket;
  std::unique_ptr<std::thread> receiverThread = nullptr;
  // Limit receive error log to every 3 seconds
  std::chrono::steady_clock::time_point m_last_receive_error_log =
      std::chrono::steady_clock::now();
};

static const std::string ADDRESS_LOCALHOST = "127.0.0.1";
static const std::string ADDRESS_ANY = "0.0.0.0";
}  // namespace openhd

#endif  // OPENHD_OPENHD_UDP_H
