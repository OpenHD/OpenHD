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

#include "AirTelemetry.h"

#include "battery/parameters.h"
#include "endpoints/SerialPortDiscovery.h"
#include "openhd_spdlog.h"
#include "openhd_telemetry_recorder.h"
#include "openhd_temporary_air_or_ground.h"
#include "openhd_util.h"
#include "openhd_plugin_manager.h"
#include "video_feedback_uart.h"

std::vector<openhd::Setting> AirTelemetry::get_all_settings() {
  std::vector<openhd::Setting> ret{};
  openhd::battery::register_parameters(
      ret, *m_air_settings, [this](const openhd::battery::Inputs& inputs) {
        m_ohd_main_component->set_battery_inputs(inputs);
      });
  using namespace openhd::telemetry;
  auto c_fc_uart_connection_type = [this](std::string, std::string value) {
    // We just accept anything
    m_air_settings->unsafe_get_settings().fc_uart_connection_type = value;
    m_air_settings->persist();
    setup_uart();
    return true;
  };
  auto c_fc_uart_baudrate = [this](std::string, int value) {
    if (!SerialEndpoint::is_valid_linux_baudrate(value)) return false;
    m_air_settings->unsafe_get_settings().fc_uart_baudrate = value;
    m_air_settings->persist();
    setup_uart();
    return true;
  };
  auto c_fc_uart_flow_control = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) {
      return false;
    }
    m_air_settings->unsafe_get_settings().fc_uart_flow_control = value;
    m_air_settings->persist();
    setup_uart();
    return true;
  };
  auto c_fc_battery_n_cells = [this](std::string, int value) {
    if (value < 0) return false;
    m_air_settings->unsafe_get_settings().fc_battery_n_cells = value;
    m_air_settings->persist(false);
    return true;
  };

  auto c_adsb_enable = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_air_settings->unsafe_get_settings().adsb_enable = value == 1;
    m_air_settings->persist();
    m_components.request_adsb(value == 1);
    return true;
  };
  auto c_fc_sys_id = [this](std::string, int value) {
    if (value < 0 || value > 254 || value == OHD_SYS_ID_GROUND ||
        value == OHD_SYS_ID_AIR || value == QOPENHD_SYS_ID) {
      return false;
    }
    m_air_settings->unsafe_get_settings().fc_sys_id = value;
    m_air_settings->persist(false);
    if (m_ohd_main_component) {
      m_ohd_main_component->set_fc_sys_id(static_cast<uint8_t>(value));
    }
    return true;
  };
  auto c_openhd_uart_conn = [this](std::string, std::string value) {
    m_air_settings->unsafe_get_settings().openhd_uart_telemetry_connection =
        value;
    m_air_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_enable = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_air_settings->unsafe_get_settings().openhd_uart_telemetry_enabled = value;
    m_air_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_baud = [this](std::string, int value) {
    if (!SerialEndpoint::is_valid_linux_baudrate(value)) return false;
    m_air_settings->unsafe_get_settings().openhd_uart_telemetry_baudrate =
        value;
    m_air_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_flow = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_air_settings->unsafe_get_settings().openhd_uart_telemetry_flow_control =
        value;
    m_air_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_prio_rc = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_air_settings->unsafe_get_settings().openhd_uart_priority_rc = value;
    m_air_settings->persist(false);
    return true;
  };
  auto c_openhd_uart_prio_ohd = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_air_settings->unsafe_get_settings().openhd_uart_priority_openhd = value;
    m_air_settings->persist(false);
    return true;
  };
  auto c_openhd_uart_prio_fc = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_air_settings->unsafe_get_settings().openhd_uart_priority_fc = value;
    m_air_settings->persist(false);
    return true;
  };
  auto c_telemetry_logging = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_air_settings->unsafe_get_settings().telemetry_logging_enabled = value;
    m_air_settings->persist(false);
    openhd::TelemetryRecorder::instance().set_enabled(value != 0);
    return true;
  };
  auto c_openhd_logging = [](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    return openhd::log::set_persistent_logging_enabled(value != 0, true);
  };
  auto c_sbus_enable = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_air_settings->unsafe_get_settings().sbus_out_enabled = value;
    m_air_settings->persist();
    setup_sbus_output();
    return true;
  };
  auto c_sbus_device = [this](std::string, std::string value) {
    m_air_settings->unsafe_get_settings().sbus_uart_device = value;
    m_air_settings->persist();
    setup_sbus_output();
    return true;
  };
  auto c_sbus_rate = [this](std::string, int value) {
    if (value < 1 || value > 200) return false;
    m_air_settings->unsafe_get_settings().sbus_update_rate_hz = value;
    m_air_settings->persist();
    setup_sbus_output();
    return true;
  };
  ret.push_back(openhd::Setting{
      air::FC_UART_CONNECTION_TYPE,
      openhd::StringSetting{
          m_air_settings->get_settings().fc_uart_connection_type,
          c_fc_uart_connection_type},
      [this] {
          const auto& value =
              m_air_settings->get_settings().fc_uart_connection_type;
          return openhd::telemetry::serial_port_metadata(
              value, serial_openhd_param_to_linux_fd(value, SerialPortRole::Flight)
                         .value_or(""));
      }});
  for (const auto& id : {"FC_FW_INFO", "FC_FW_EVID"}) {
    const auto read = [this, id = std::string(id)] {
      const auto r = m_ohd_main_component->fc_firmware_result();
      if (id == "FC_FW_EVID") return nlohmann::json{{"gen", r.generation},
          {"type", int(r.firmware)}, {"evidence", r.evidence.substr(0, 88)}}.dump();
      return nlohmann::json{{"type", int(r.firmware)}, {"sys", r.system},
          {"comp", r.component}, {"gen", r.generation}, {"ver", r.version},
          {"confidence", r.confidence}}.dump();
    };
    ret.push_back(openhd::Setting{id, openhd::StringSetting{read(),
        [](std::string, std::string) { return false; }, read}, nullptr, true});
  }
  ret.push_back(openhd::Setting{
      air::FC_UART_BAUD_RATE,
      openhd::IntSetting{
          static_cast<int>(m_air_settings->get_settings().fc_uart_baudrate),
          c_fc_uart_baudrate}});
  ret.push_back(openhd::Setting{
      air::FC_UART_FLOW_CONTROL,
      openhd::IntSetting{
          static_cast<int>(m_air_settings->get_settings().fc_uart_flow_control),
          c_fc_uart_flow_control}});
  ret.push_back(openhd::Setting{
      air::FC_BATT_N_CELLS,
      openhd::IntSetting{
          static_cast<int>(m_air_settings->get_settings().fc_battery_n_cells),
          c_fc_battery_n_cells}});
  ret.push_back(openhd::Setting{
      air::FC_SYS_ID_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_air_settings->get_settings().fc_sys_id),
          c_fc_sys_id}});
  ret.push_back(openhd::Setting{
      air::OPENHD_UART_TELEMETRY_PARAM,
      openhd::StringSetting{
          m_air_settings->get_settings().openhd_uart_telemetry_connection,
          c_openhd_uart_conn},
      [this] {
          const auto& value =
              m_air_settings->get_settings().openhd_uart_telemetry_connection;
          return openhd::telemetry::serial_port_metadata(
              value, serial_openhd_param_to_linux_fd(value, SerialPortRole::OpenHD)
                         .value_or(""));
      }});
  ret.push_back(openhd::Setting{
      air::OPENHD_UART_TELEMETRY_ENABLE_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_air_settings->get_settings().openhd_uart_telemetry_enabled),
          c_openhd_uart_enable}});
  ret.push_back(openhd::Setting{
      air::OPENHD_UART_TELEMETRY_BAUD_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_air_settings->get_settings().openhd_uart_telemetry_baudrate),
          c_openhd_uart_baud}});
  ret.push_back(openhd::Setting{
      air::OPENHD_UART_TELEMETRY_FLOW_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_air_settings->get_settings()
                               .openhd_uart_telemetry_flow_control),
          c_openhd_uart_flow}});
  ret.push_back(openhd::Setting{
      air::OPENHD_UART_PRIORITY_RC_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_air_settings->get_settings().openhd_uart_priority_rc),
          c_openhd_uart_prio_rc}});
  ret.push_back(openhd::Setting{
      air::OPENHD_UART_PRIORITY_OHD_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_air_settings->get_settings().openhd_uart_priority_openhd),
          c_openhd_uart_prio_ohd}});
  ret.push_back(openhd::Setting{
      air::OPENHD_UART_PRIORITY_FC_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_air_settings->get_settings().openhd_uart_priority_fc),
          c_openhd_uart_prio_fc}});
  ret.push_back(openhd::Setting{
      air::TELEMETRY_LOGGING_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_air_settings->get_settings().telemetry_logging_enabled),
          c_telemetry_logging}});
  ret.push_back(openhd::Setting{
      air::OPENHD_LOGGING_PARAM,
      openhd::IntSetting{
          static_cast<int>(openhd::log::persistent_logging_enabled()),
          c_openhd_logging,
          []() {
            return static_cast<int>(
                openhd::log::persistent_logging_enabled());
          }}});
  ret.push_back(openhd::Setting{
      air::ADSB_ENABLE_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_air_settings->get_settings().adsb_enable),
          c_adsb_enable}});
  ret.push_back(openhd::Setting{
      air::SBUS_OUT_ENABLE_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_air_settings->get_settings().sbus_out_enabled),
          c_sbus_enable}});
  ret.push_back(openhd::Setting{
      air::SBUS_OUT_DEVICE_PARAM,
      openhd::StringSetting{
          m_air_settings->get_settings().sbus_uart_device, c_sbus_device},
      [this] {
          const auto& value =
              m_air_settings->get_settings().sbus_uart_device;
          return openhd::telemetry::serial_port_metadata(
              value, OHDUtil::str_equal(value, "DEFAULT") ? "/dev/Sbus" : value);
      }});
  ret.push_back(openhd::Setting{
      air::SBUS_OUT_RATE_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_air_settings->get_settings().sbus_update_rate_hz),
          c_sbus_rate}});
  auto autofocus = openhd::create_read_only_int("CAM_AF_MASK", 0);
  std::get<openhd::IntSetting>(autofocus.setting).get_callback = []() {
    return static_cast<int>(openhd::LinkActionHandler::instance().camera_autofocus_mask.load());
  };
  ret.push_back(std::move(autofocus));
  ret.push_back(openhd::create_read_only_int(
      "SIYI_ACTIVE",
      openhd::PluginManager::instance().is_plugin_loaded("siyi") ? 1 : 0));
  ret.push_back(openhd::create_read_only_int(
      "TOPOTEK_ACTIVE",
      openhd::PluginManager::instance().is_plugin_loaded("topotek") ? 1 : 0));
  ret.push_back(openhd::create_read_only_int(
      "CAM_CTRL_ACTIVE",
      (openhd::PluginManager::instance().is_plugin_loaded("siyi") ||
       openhd::PluginManager::instance().is_plugin_loaded("topotek"))
          ? 1
          : 0));
  // and this allows an advanced user to change its air unit to a ground unit
  // only expose this setting if OpenHD uses the file workaround to figure out
  // air or ground.
  if (openhd::tmp::file_air_or_ground_exists()) {
    auto c_config_boot_as_air = [](std::string, int value) {
      return openhd::tmp::handle_telemetry_change(value);
    };
    ret.push_back(openhd::Setting{"CONFIG_BOOT_AIR",
                                  openhd::IntSetting{1, c_config_boot_as_air}});
  }
  if (m_opt_gpio_control != nullptr) {
    OHDUtil::vec_append(ret, m_opt_gpio_control->get_all_settings());
  }
  openhd::testing::append_dummy_if_empty(ret);
  return ret;
}
