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

#ifndef OPENHD_TELEMETRY_GROUNDTELEMETRY_H
#define OPENHD_TELEMETRY_GROUNDTELEMETRY_H

#include <atomic>
#include <optional>

#include "GroundTelemetrySettings.h"
#include "endpoints/SerialEndpoint.h"
#include "endpoints/TCPEndpoint.h"
#include "endpoints/UDPEndpoint.h"
#include "endpoints/LinkEndpoint.h"
#include "internal/OHDMainComponent.h"
#include "internal/UartDeduplicator.h"
#include "internal/UartPrioritizer.h"
#include "mavsdk_temporary/XMavlinkParamProvider.h"
#include "openhd_action_handler.h"
#include "openhd_external_device.h"
#include "openhd_link.hpp"
#include "openhd_settings_imp.h"
#include "openhd_spdlog.h"

#ifdef OPENHD_TELEMETRY_SDL_FOR_JOYSTICK_FOUND
#include "rc/JoystickReader.h"
#include "rc/RcJoystickSender.h"
#endif

/**
 * OpenHD Ground telemetry. Assumes a air instance running on the air pi.
 */
class GroundTelemetry : public MavlinkSystem {
 public:
  explicit GroundTelemetry(bool ignoreSerial = false);
  GroundTelemetry(const GroundTelemetry&) = delete;
  GroundTelemetry(const GroundTelemetry&&) = delete;
  ~GroundTelemetry();
  /**
   * Telemetry will run infinite in its own threads until terminate is set to
   * true
   * @param enableExtendedLogging be really verbose on logging.
   */
  void loop_infinite(bool& terminate, bool enableExtendedLogging = false);
  /**
   * @return verbose string about the current state, for debugging
   */
  [[nodiscard]] std::string create_debug() const;
  /**
   * add settings to the generic mavlink parameter server
   * changes are propagated back through the settings instances
   * @param settings the settings to add
   */
  void add_settings_generic(const std::vector<openhd::Setting>& settings);
  /**
   * must be called once all settings have been added, this is needed to avoid
   * an invariant parameter set
   */
  void settings_generic_ready();
  // Add the IP of another Ground station client, to start forwarding telemetry
  // data there
  void add_external_ground_station_ip(const openhd::ExternalDevice& ext_device);
  void remove_external_ground_station_ip(
      const openhd::ExternalDevice& ext_device);
  /**
   * The link handle can be set later after instantiation - until it is set,
   * messages from/to the air unit are just discarded.
   */
  void set_link_handle(std::shared_ptr<OHDLink> link);
  void configure_openhd_uart_telemetry(
      const std::optional<std::string>& device_path);

 private:
  // called every time one or more messages from the air unit are received
  void on_messages_air_unit(const std::vector<MavlinkMessage>& messages);
  // send messages to the air unit, lossy
  void send_messages_air_unit(const std::vector<MavlinkMessage>& messages);
  // called every time one or more messages are received from any of the clients
  // connected to the Ground Station (For Example QOpenHD)
  void on_messages_ground_station_clients(
      const std::vector<MavlinkMessage>& messages);
  // called when messages are received via the optional tracker UART
  void on_messages_tracker(std::vector<MavlinkMessage>& messages);
  // send one or more messages to all clients connected to the ground station,
  // for example QOpenHD
  void send_messages_ground_station_clients(
      const std::vector<MavlinkMessage>& messages);
  // send one or more messages over the optional tracker UART connection
  void send_messages_tracker(const std::vector<MavlinkMessage>& messages);
  std::vector<openhd::Setting> get_all_settings();
  void setup_uart();
  void setup_openhd_uart_telemetry();
  // Must be called with m_components_lock held. The parameter callback only
  // changes the requested state; the telemetry loop owns component lifetime.
  void sync_adsb_component_locked();
  [[nodiscard]] UartPriorityProfile get_openhd_uart_priority_profile() const;
#ifdef OPENHD_TELEMETRY_SDL_FOR_JOYSTICK_FOUND
  void enable_joystick();
  void disable_joystick();
#endif  // OPENHD_TELEMETRY_SDL_FOR_JOYSTICK_FOUND
 private:
  std::shared_ptr<spdlog::logger> m_console;
  std::unique_ptr<openhd::telemetry::ground::SettingsHolder> m_gnd_settings;
  // Mavlink to / from gcs station(s)
  std::unique_ptr<UDPEndpoint> m_gcs_endpoint = nullptr;
  // mavlink out via serial for tracker or similar
  std::unique_ptr<SerialEndpointManager> m_endpoint_tracker = nullptr;
  std::unique_ptr<SerialEndpointManager> m_openhd_uart_serial = nullptr;
  // EXP - always on TCP mavlink server
  std::unique_ptr<TCPEndpoint> m_tcp_server = nullptr;
  // send/receive data via the active link
  std::unique_ptr<LinkEndpoint> m_link_endpoint;
  UartDeduplicator m_uart_deduplicator;
  UartPrioritizer m_uart_prioritizer;
  std::shared_ptr<OHDMainComponent> m_ohd_main_component;
  std::mutex m_components_lock;
  std::vector<std::shared_ptr<MavlinkComponent>> m_components;
  std::shared_ptr<MavlinkComponent> m_adsb_component;
  std::atomic_bool m_adsb_enabled_requested{false};
  std::shared_ptr<XMavlinkParamProvider> m_generic_mavlink_param_provider;
  //
#ifdef OPENHD_TELEMETRY_SDL_FOR_JOYSTICK_FOUND
  std::unique_ptr<RcJoystickSender> m_rc_joystick_sender = nullptr;
  bool m_joystick_monitor = false;
#endif
  const bool m_ignoreSerial;
};

#endif  // OPENHD_TELEMETRY_GROUNDTELEMETRY_H
