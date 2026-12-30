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

#ifndef XMAVLINKSERVICE_MENDPOINT_H
#define XMAVLINKSERVICE_MENDPOINT_H

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <sstream>
#include <utility>

#include "../mav_helper.h"
#include "../mav_include.h"
#include "openhd_spdlog.h"
#include "TelemetryDiagnostics.h"

// Mavlink Endpoint
// A Mavlink endpoint hides away the underlying connection - e.g. UART, TCP, Wave.
// It has a (implementation-specific) method to send messages (sendMessage) and
// (implementation-specific) continuously forwards new incoming messages via a
// callback. It MUST also hide away any problems that could exist with this
// endpoint - e.g. a disconnecting UART. If (for example) in case of UART the
// connection is lost, it should just try to reconnect and as soon as the
// connection has been re-established, continue working as if nothing happened.
// This "send/receive data when possible, otherwise do nothing" behaviour fits
// well with the mavlink paradigm: https://mavlink.io/en/services/heartbeat.html
// "A component is considered to be connected to the network if its HEARTBEAT
// message is regularly received, and disconnected if a number of expected
// messages are not received."
// => A endpoint is considered alive it has received any mavlink messages in the
// last X seconds.
class MEndpoint {
 public:
  /**
   * The implementation-specific constructor SHOULD try and establish a
   * connection as soon as possible And re-establish the connection when
   * disconnected.
   * @param tag a tag for debugging.
   * @param mavlink_channel the mavlink channel to use for parsing.
   */
  explicit MEndpoint(std::string tag,
                     bool debug_mavlink_msg_packet_loss = false);
  /**
   * send one or more messages via this endpoint.
   * If the endpoint is silently disconnected, this MUST NOT FAIL/CRASH.
   * This calls the underlying implementation's sendMessageImpl() function (pure
   * virtual) and increases the sent message count
   * @param messages the messages to send
   */
  void sendMessages(const std::vector<MavlinkMessage>& messages);
  /**
   * register a callback that is called every time
   * this endpoint has received a new message
   * @param cb the callback function to register that is then called with a
   * message every time a new full mavlink message has been parsed
   */
  void registerCallback(MAV_MSG_CALLBACK cb);
  /**
   * If (for some reason) you need to reason if this endpoint is alive, just
   * check if it has received any mavlink messages in the last X seconds
   */
  [[nodiscard]] bool isAlive() const;
  /**
   * @return info about this endpoint, for debugging
   */
  [[nodiscard]] std::string createInfo() const;
  // can be public since immutable
  const std::string TAG;

 protected:
  // parse new data as it comes in, extract mavlink messages and forward them on
  // the registered callback (if it has been registered)
  void parseNewData(const uint8_t* data, int data_len);
  struct Parser {
    mavlink_message_t buffer{};
    mavlink_status_t status{};
  };
  // Return true only for a valid GCS heartbeat from this parser's peer.
  bool parsePeerData(const uint8_t* data, int data_len, Parser& parser);
  void reset_parser() { m_parser = {}; }
  // this one is special, since mavsdk in this case has already done the message
  // parsing
  void parseNewDataEmulateForMavsdk(mavlink_message_t msg) {
    onNewMavlinkMessages({MavlinkMessage{msg}});
  }
  // Must be overridden by the implementation
  // Returns true if the message(s) have been properly sent (e.g. a connection
  // exists on connection-based endpoints) false otherwise
  virtual bool sendMessagesImpl(
      const std::vector<MavlinkMessage>& messages) = 0;

 private:
  std::mutex m_callback_mutex;
  MAV_MSG_CALLBACK m_callback = nullptr;
  // increases message count and forwards the messages via the callback if
  // registered.
  void onNewMavlinkMessages(std::vector<MavlinkMessage> messages);
  mavlink_status_t receiveMavlinkStatus{};
  Parser m_parser;
  std::chrono::steady_clock::time_point lastMessage{};
  int m_n_messages_received = 0;
  // sendMessage() might be called by different threads.
  std::atomic<int> m_n_messages_sent = 0;
  std::atomic<int> m_n_messages_send_failed = 0;

 private:
  // Used to measure incoming / outgoing bits per second
  std::atomic<int> m_tx_n_bytes{0};
  int m_rx_n_bytes = 0;

 private:
  const bool m_debug_mavlink_msg_packet_loss;
  mavlink_status_t m_last_status;
  TelemetryDiagnostics m_diagnostics;
};

#endif  // XMAVLINKSERVICE_MENDPOINT_H
