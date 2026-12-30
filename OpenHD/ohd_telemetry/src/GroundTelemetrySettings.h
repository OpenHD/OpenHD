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

#ifndef OPENHD_OPENHD_OHD_TELEMETRY_SRC_GROUNDTELEMETRYSETTINGS_H_
#define OPENHD_OPENHD_OHD_TELEMETRY_SRC_GROUNDTELEMETRYSETTINGS_H_

#include <map>

#include "battery/settings.h"
#include "openhd_settings_directories.h"
#include "openhd_settings_persistent.h"

namespace openhd::telemetry::ground {

// We use an empty string for "serial disabled"
static constexpr auto UART_CONNECTION_TYPE_DISABLE = "";
static constexpr int DEFAULT_FC_SYS_ID = 1;

struct Settings {
  openhd::battery::Slots batteries = openhd::battery::defaults();
  bool enable_rc_over_joystick = false;
  int rc_over_joystick_update_rate_hz = 30;
  std::string rc_channel_mapping =
      "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18";
  int fc_sys_id = DEFAULT_FC_SYS_ID;
  // This is for outputting FC mavlink data via serial on the ground station
  std::string gnd_uart_connection_type = UART_CONNECTION_TYPE_DISABLE;
  int gnd_uart_baudrate = 115200;
  bool gnd_uart_flow_control = false;
  // Full bidirectional OpenHD unit-to-unit telemetry link. Ground-side GCS and
  // tracker serial outputs remain separate endpoints.
  std::string openhd_uart_telemetry_connection = UART_CONNECTION_TYPE_DISABLE;
  bool openhd_uart_telemetry_enabled = true;
  int openhd_uart_telemetry_baudrate = 115200;
  bool openhd_uart_telemetry_flow_control = false;
  int openhd_uart_priority_rc = 3;
  int openhd_uart_priority_openhd = 2;
  int openhd_uart_priority_fc = 1;
  bool telemetry_logging_enabled = false;
  bool adsb_enable = false;
  bool udp_gcs_video = false;
};

static constexpr auto OPENHD_UART_TELEMETRY_PARAM = "OHD_UART_TLM";
static constexpr auto OPENHD_UART_TELEMETRY_ENABLE_PARAM = "OHD_UART_EN";
static constexpr auto OPENHD_UART_TELEMETRY_BAUD_PARAM = "OHD_UART_BAUD";
static constexpr auto OPENHD_UART_TELEMETRY_FLOW_PARAM = "OHD_UART_FLW";
static constexpr auto OPENHD_UART_PRIORITY_RC_PARAM = "UART_PRI_RC";
static constexpr auto OPENHD_UART_PRIORITY_OHD_PARAM = "UART_PRI_OHD";
static constexpr auto OPENHD_UART_PRIORITY_FC_PARAM = "UART_PRI_FC";
static constexpr auto TELEMETRY_LOGGING_PARAM = "LOG_MAVLINK";
static constexpr auto OPENHD_LOGGING_PARAM = "LOG_OPENHD";
static constexpr auto ADSB_ENABLE_PARAM = "ADSB_ENABLE";
static constexpr auto UDP_GCS_VIDEO_PARAM = "G_UDP_GCS";
static constexpr auto FC_SYS_ID_PARAM = "FC_SYS_ID";
static constexpr auto TRACKER_UART_BAUD_PARAM = "TRACK_UART_BAUD";
static constexpr auto TRACKER_UART_FLOW_PARAM = "TRACK_UART_FLOW";

static bool valid_joystick_update_rate(int value) {
  return value >= 1 && value <= 150;
}

class SettingsHolder : public openhd::PersistentSettings<Settings> {
 public:
  SettingsHolder()
      : openhd::PersistentSettings<Settings>(
            openhd::get_telemetry_settings_directory()) {
    init();
  }

 private:
  [[nodiscard]] std::string get_unique_filename() const override {
    return "ground_settings.json";
  }
  [[nodiscard]] Settings create_default() const override { return Settings{}; }
  std::optional<Settings> impl_deserialize(
      const std::string& file_as_string) const override;
  std::string imp_serialize(const Settings& data) const override;
};

}  // namespace openhd::telemetry::ground

#endif  // OPENHD_OPENHD_OHD_TELEMETRY_SRC_GROUNDTELEMETRYSETTINGS_H_
