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

#include "GroundTelemetry.h"

#include "battery/parameters.h"
#include "endpoints/SerialPortDiscovery.h"
#include "openhd_spdlog.h"
#include "openhd_external_device.h"
#include "openhd_telemetry_recorder.h"
#include "openhd_temporary_air_or_ground.h"
#include "openhd_util.h"
#include "openhd_plugin_manager.h"
#include "video_feedback_uart.h"

std::vector<openhd::Setting> GroundTelemetry::get_all_settings() {
  std::vector<openhd::Setting> ret{};
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::UDP_GCS_VIDEO_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_gnd_settings->get_settings().udp_gcs_video),
          [this](std::string, int value) {
            if (!openhd::validate_yes_or_no(value)) return false;
            m_gnd_settings->unsafe_get_settings().udp_gcs_video = value != 0;
            m_gnd_settings->persist(false);
            openhd::ExternalDeviceManager::instance().media().allow_gcs(value != 0);
            return true;
          }}});
  openhd::battery::register_parameters(
      ret, *m_gnd_settings, [this](const openhd::battery::Inputs& inputs) {
        m_ohd_main_component->set_battery_inputs(inputs);
      });
  // and this allows an advanced user to change its air unit to a ground unit
  // only expose this setting if OpenHD uses the file workaround to figure out
  // air or ground.
  if (openhd::tmp::file_air_or_ground_exists()) {
    auto c_config_boot_as_air = [](std::string, int value) {
      return openhd::tmp::handle_telemetry_change(value);
    };
    ret.push_back(openhd::Setting{"CONFIG_BOOT_AIR",
                                  openhd::IntSetting{0, c_config_boot_as_air}});
  }
  auto c_fc_sys_id = [this](std::string, int value) {
    if (value < 0 || value > 254 || value == OHD_SYS_ID_GROUND ||
        value == OHD_SYS_ID_AIR || value == QOPENHD_SYS_ID) {
      return false;
    }
    m_gnd_settings->unsafe_get_settings().fc_sys_id = value;
    m_gnd_settings->persist(false);
    if (m_ohd_main_component) {
      m_ohd_main_component->set_fc_sys_id(static_cast<uint8_t>(value));
    }
    return true;
  };
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::FC_SYS_ID_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_gnd_settings->get_settings().fc_sys_id),
          c_fc_sys_id}});
#ifdef OPENHD_TELEMETRY_SDL_FOR_JOYSTICK_FOUND
  if (true) {
    auto c_config_enable_joystick = [this](std::string, int value) {
      if (!openhd::validate_yes_or_no(value)) return false;
      m_gnd_settings->unsafe_get_settings().enable_rc_over_joystick = value;
      m_gnd_settings->persist();
      if (m_gnd_settings->unsafe_get_settings().enable_rc_over_joystick) {
        enable_joystick();
      } else if (m_joystick_monitor && m_rc_joystick_sender) {
        m_rc_joystick_sender->set_transmit_enabled(false);
      } else {
        disable_joystick();
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        "ENABLE_JOY_RC",
        openhd::IntSetting{
            static_cast<int>(
                m_gnd_settings->get_settings().enable_rc_over_joystick),
            c_config_enable_joystick}});
    ret.push_back(openhd::Setting{"JOY_MAP_V2", openhd::IntSetting{1, nullptr}, nullptr, true});
    ret.push_back(openhd::Setting{"JOY_MONITOR", openhd::IntSetting{0,
        [this](std::string, int value) {
          if (!openhd::validate_yes_or_no(value)) return false;
          m_joystick_monitor = value != 0;
          if (m_joystick_monitor) enable_joystick();
          if (m_rc_joystick_sender) m_rc_joystick_sender->set_monitor_enabled(m_joystick_monitor);
          if (!m_joystick_monitor && !m_gnd_settings->get_settings().enable_rc_over_joystick)
            disable_joystick();
          return true;
        }}});
    // We always expose these params, regardless if joy is enabled or disabled
    auto c_rc_over_joystick_update_rate_hz = [this](std::string, int value) {
      if (!openhd::telemetry::ground::valid_joystick_update_rate(value))
        return false;
      m_gnd_settings->unsafe_get_settings().rc_over_joystick_update_rate_hz =
          value;
      m_gnd_settings->persist();
      if (m_rc_joystick_sender) {
        m_rc_joystick_sender->change_update_rate(value);
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        "RC_UPDATE_HZ",
        openhd::IntSetting{
            static_cast<int>(
                m_gnd_settings->get_settings().rc_over_joystick_update_rate_hz),
            c_rc_over_joystick_update_rate_hz}});
    auto c_rc_over_joystick_channel_mapping = [this](std::string,
                                                     std::string value) {
      m_console->debug("Change channel mapping {}", value);
      const auto parsed = openhd::convert_string_to_channel_mapping(value);
      if (parsed == std::nullopt) {
        m_console->warn("Not a valid channel mapping");
        return false;
      }
      m_gnd_settings->unsafe_get_settings().rc_channel_mapping = value;
      m_gnd_settings->persist();
      if (m_rc_joystick_sender) {
        m_rc_joystick_sender->update_channel_mapping(parsed.value());
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        "RC_CHAN_MAP",
        openhd::StringSetting{m_gnd_settings->get_settings().rc_channel_mapping,
                              c_rc_over_joystick_channel_mapping}});
  }
#endif
  if (true) {
    auto c_gnd_uart_connection_type = [this](std::string, std::string value) {
      if (!value.empty() && value != "DEFAULT" && !OHDFilesystemUtil::exists(value)) {
        m_console->warn("{} is not a valid serial", value);
      }
      m_gnd_settings->unsafe_get_settings().gnd_uart_connection_type = value;
      m_gnd_settings->persist();
      setup_uart();
      return true;
    };
    auto c_gnd_uart_baudrate = [this](std::string, int value) {
      if (!SerialEndpoint::is_valid_linux_baudrate(value)) return false;
      m_gnd_settings->unsafe_get_settings().gnd_uart_baudrate = value;
      m_gnd_settings->persist();
      setup_uart();
      return true;
    };
    auto c_gnd_uart_flow = [this](std::string, int value) {
      if (!openhd::validate_yes_or_no(value)) return false;
      m_gnd_settings->unsafe_get_settings().gnd_uart_flow_control = value;
      m_gnd_settings->persist();
      setup_uart();
      return true;
    };
    ret.push_back(openhd::Setting{
        "TRACKER_UART_OUT",
        openhd::StringSetting{
            m_gnd_settings->get_settings().gnd_uart_connection_type,
            c_gnd_uart_connection_type},
        [this] {
            const auto& value =
                m_gnd_settings->get_settings().gnd_uart_connection_type;
            return openhd::telemetry::serial_port_metadata(
                value, serial_openhd_param_to_linux_fd(value, SerialPortRole::Tracker)
                           .value_or(""));
        }});
    ret.push_back(openhd::Setting{
        openhd::telemetry::ground::TRACKER_UART_BAUD_PARAM,
        openhd::IntSetting{
            static_cast<int>(m_gnd_settings->get_settings().gnd_uart_baudrate),
            c_gnd_uart_baudrate}});
    ret.push_back(openhd::Setting{
        openhd::telemetry::ground::TRACKER_UART_FLOW_PARAM,
        openhd::IntSetting{
            static_cast<int>(
                m_gnd_settings->get_settings().gnd_uart_flow_control),
            c_gnd_uart_flow}});
  }
  auto c_openhd_uart_conn = [this](std::string, std::string value) {
    m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_connection =
        value;
    m_gnd_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_enable = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_enabled = value;
    m_gnd_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_baud = [this](std::string, int value) {
    if (!SerialEndpoint::is_valid_linux_baudrate(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_baudrate =
        value;
    m_gnd_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_flow = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_flow_control =
        value;
    m_gnd_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_prio_rc = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_priority_rc = value;
    m_gnd_settings->persist(false);
    return true;
  };
  auto c_openhd_uart_prio_ohd = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_priority_openhd = value;
    m_gnd_settings->persist(false);
    return true;
  };
  auto c_openhd_uart_prio_fc = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_priority_fc = value;
    m_gnd_settings->persist(false);
    return true;
  };
  auto c_telemetry_logging = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_gnd_settings->unsafe_get_settings().telemetry_logging_enabled = value;
    m_gnd_settings->persist(false);
    openhd::TelemetryRecorder::instance().set_enabled(value != 0);
    return true;
  };

  auto c_adsb_enable = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_gnd_settings->unsafe_get_settings().adsb_enable = value == 1;
    m_gnd_settings->persist();
    m_components.request_adsb(value == 1);
    return true;
  };
  auto c_openhd_logging = [](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    return openhd::log::set_persistent_logging_enabled(value != 0, true);
  };
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_TELEMETRY_PARAM,
      openhd::StringSetting{
          m_gnd_settings->get_settings().openhd_uart_telemetry_connection,
          c_openhd_uart_conn},
      [this] {
          const auto& value =
              m_gnd_settings->get_settings().openhd_uart_telemetry_connection;
          return openhd::telemetry::serial_port_metadata(
              value, serial_openhd_param_to_linux_fd(value, SerialPortRole::OpenHD)
                         .value_or(""));
      }});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_TELEMETRY_ENABLE_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_telemetry_enabled),
          c_openhd_uart_enable}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_TELEMETRY_BAUD_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_telemetry_baudrate),
          c_openhd_uart_baud}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_TELEMETRY_FLOW_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_gnd_settings->get_settings()
                               .openhd_uart_telemetry_flow_control),
          c_openhd_uart_flow}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_PRIORITY_RC_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_priority_rc),
          c_openhd_uart_prio_rc}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_PRIORITY_OHD_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_priority_openhd),
          c_openhd_uart_prio_ohd}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_PRIORITY_FC_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_priority_fc),
          c_openhd_uart_prio_fc}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::TELEMETRY_LOGGING_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().telemetry_logging_enabled),
          c_telemetry_logging}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_LOGGING_PARAM,
      openhd::IntSetting{
          static_cast<int>(openhd::log::persistent_logging_enabled()),
          c_openhd_logging,
          []() {
            return static_cast<int>(
                openhd::log::persistent_logging_enabled());
          }}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::ADSB_ENABLE_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_gnd_settings->get_settings().adsb_enable),
          c_adsb_enable}});
  openhd::testing::append_dummy_if_empty(ret);
  return ret;
}
