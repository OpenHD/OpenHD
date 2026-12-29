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

#ifndef OPENHD_TELEMETRY_AIRTELEMETRY_H
#define OPENHD_TELEMETRY_AIRTELEMETRY_H

#include <atomic>
#include <optional>
#include <string>

#include "endpoints/SerialEndpoint.h"
#include "internal/OHDMainComponent.h"
#include "internal/UartDeduplicator.h"
#include "internal/UartPrioritizer.h"
#include "openhd_link_statistics.hpp"
#include "openhd_platform.h"
#include "openhd_settings_imp.h"
#include "routing/MavlinkSystem.hpp"
//
#include "AirTelemetrySettings.h"
#include "endpoints/TCPEndpoint.h"
#include "endpoints/LinkEndpoint.h"
#include "gpio_control/RaspberryPiGPIOControl.h"
#include "mavsdk_temporary/XMavlinkParamProvider.h"
#include "rc/SbusOutput.h"
#include "openhd_action_handler.h"
#include "openhd_link.hpp"
#include "openhd_spdlog.h"

/**
 * OpenHD Air telemetry. Assumes a Ground instance running on the ground pi.
 */
class AirTelemetry : public MavlinkSystem {
 public:
  explicit AirTelemetry(bool ignoreSerial = false);
  AirTelemetry(const AirTelemetry&) = delete;
  AirTelemetry(const AirTelemetry&&) = delete;
  ~AirTelemetry();
  /**
   * Telemetry will run infinite in its own threads until terminate is set to
   * true
   * @param enableExtendedLogging be really verbose on logging.
   */
  void loop_infinite(bool& terminate, bool enableExtendedLogging = false);
  /**
   * @return verbose string about the current state, for debugging
   */
  [[nodiscard]] std::string create_debug();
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
  /**
   * On the air unit we use mavlink to change camera settings. We have exactly
   * one mavlink param server per camera
   * @param camera_index 0 for primary camera, 1 for secondary camera, ...
   * @param settings the settings for this camera
   */
  void add_settings_camera_component(
      int camera_index, const std::vector<openhd::Setting>& settings);
  /**
   * The link handle can be set later after instantiation - until it is set,
   * messages from/to the ground unit are just discarded.
   */
  void set_link_handle(std::shared_ptr<OHDLink> link);
  void configure_openhd_uart_telemetry(
      const std::optional<std::string>& device_path);

 private:
  // send a mavlink message to the flight controller connected to the air unit
  // via UART, if connected.
  void send_messages_fc(std::vector<MavlinkMessage>& messages);
  // send mavlink messages to the ground unit, lossy
  void send_messages_ground_unit(std::vector<MavlinkMessage>& messages);
  // called every time one or more messages from the flight controller are
  // received
  void on_messages_fc(std::vector<MavlinkMessage>& messages);
  // called every time one or more messages from the ground unit are received
  void on_messages_ground_unit(std::vector<MavlinkMessage>& messages);
  std::vector<MavlinkMessage> process_plugin_camera_controls(
      const std::vector<MavlinkMessage>& messages);
  // R.N only on air, and only FC uart settings
  [[nodiscard]] UartPriorityProfile get_openhd_uart_priority_profile() const;
  std::vector<openhd::Setting> get_all_settings();
  void setup_uart();
  void setup_openhd_uart_telemetry();
  void setup_sbus_output();
  // Must be called with m_components_lock held. The parameter callback only
  // changes the requested state; the telemetry loop owns component lifetime.
  void sync_adsb_component_locked();

 private:
  std::unique_ptr<openhd::telemetry::air::SettingsHolder> m_air_settings;
  std::unique_ptr<SerialEndpointManager> m_fc_serial;
  std::unique_ptr<SerialEndpointManager> m_openhd_uart_serial;
  // send/receive data via the active link
  std::unique_ptr<LinkEndpoint> m_link_endpoint;
  // shared because we also push it onto our components list
  std::shared_ptr<OHDMainComponent> m_ohd_main_component;
  UartDeduplicator m_uart_deduplicator;
  UartPrioritizer m_uart_prioritizer;
  std::unique_ptr<SbusOutput> m_sbus_output;
  std::mutex m_components_lock;
  std::vector<std::shared_ptr<MavlinkComponent>> m_components;
  std::shared_ptr<MavlinkComponent> m_adsb_component;
  std::atomic_bool m_adsb_enabled_requested{false};
  std::shared_ptr<XMavlinkParamProvider> m_generic_mavlink_param_provider;
  // rpi only, allow changing gpios via settings
  std::unique_ptr<openhd::telemetry::rpi::GPIOControl> m_opt_gpio_control =
      nullptr;
  std::shared_ptr<spdlog::logger> m_console;
  std::chrono::steady_clock::time_point m_last_fc_identity{};
  const bool m_ignoreSerial;
  // EXP - always on TCP mavlink server
  std::unique_ptr<TCPEndpoint> m_tcp_server = nullptr;
};

#endif  // OPENHD_TELEMETRY_AIRTELEMETRY_H
