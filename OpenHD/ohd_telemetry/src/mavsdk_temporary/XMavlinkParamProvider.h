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

#ifndef OPENHD_OPENHD_OHD_TELEMETRY_SRC_MAV_PARAM_XMAVLINKPARAMPROVIDER_H_
#define OPENHD_OPENHD_OHD_TELEMETRY_SRC_MAV_PARAM_XMAVLINKPARAMPROVIDER_H_

#include <memory>
#include <optional>
#include <utility>

#include "openhd_settings_imp.h"
#include "metadata_ftp.h"
#include <future>
#include "routing/MavlinkComponent.hpp"

// mavsdk
#include "mavlink_message_handler.h"
#include "mavlink_parameter_receiver.h"
#include "sender_wrapper.h"

class XMavlinkParamProvider : public MavlinkComponent {
 public:
  // !!!! Note : no params are active until set_ready() is called
  // This way, there is no parameter invariance, but it is easy to forget to
  // call set_read() !!!
  explicit XMavlinkParamProvider(uint8_t sys_id, uint8_t comp_id,
                                 std::optional<std::chrono::milliseconds>
                                     opt_heartbeat_interval = std::nullopt);
  void add_param(const openhd::Setting& setting);
  // only usable when manually_set_ready is true
  void add_params(const std::vector<openhd::Setting>& settings);
  void set_ready();
  std::optional<MavlinkMessage> broadcast_read_only_string(const std::string& id);
  std::optional<MavlinkMessage> broadcast_read_only_int(const std::string& id);
  // override from component
  std::vector<MavlinkMessage> process_mavlink_messages(
      const std::vector<MavlinkMessage>& messages) override;
  // override from component
  std::vector<MavlinkMessage> generate_mavlink_messages() override;

 private:
  // mavsdk
  std::shared_ptr<mavsdk::SenderWrapper> _sender;
  std::shared_ptr<mavsdk::MavlinkMessageHandler> _mavlink_message_handler;
  std::shared_ptr<mavsdk::MavlinkParameterReceiver> _mavlink_parameter_receiver;

 private:
  std::mutex _mutex{};
  std::vector<openhd::Setting> m_registered_settings;
  openhd::settings::MetadataFtpServer m_metadata_ftp;
  struct DiagnosticSnapshot {
    std::future<std::string> task;
    std::string text;
    std::chrono::steady_clock::time_point collected{};
  };
  DiagnosticSnapshot m_support_logs;
  DiagnosticSnapshot m_usb_diagnostics;
  bool m_ready = false;
  void refresh_metadata();
  bool process_metadata(const mavlink_message_t& message);
  void poll_configuration_file();
  void apply_initial_configuration();
  std::string m_last_configuration;
  std::chrono::steady_clock::time_point m_last_configuration_check{};
  const std::optional<std::chrono::milliseconds> m_opt_heartbeat_interval;
  std::chrono::steady_clock::time_point m_last_heartbeat =
      std::chrono::steady_clock::now();
  // Dirty, when openhd updates a setting
  std::vector<openhd::Setting> m_int_settings_with_update_functionality;
  std::vector<openhd::Setting> m_string_settings_with_update_functionality;
};

#endif  // OPENHD_OPENHD_OHD_TELEMETRY_SRC_MAV_PARAM_XMAVLINKPARAMPROVIDER_H_
