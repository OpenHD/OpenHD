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

#ifndef OPENHD_WIFI_H
#define OPENHD_WIFI_H

#include <fstream>
#include <optional>
#include <string>

#include "openhd_platform.h"
#include "openhd_util.h"
#include "openhd_util_filesystem.h"

#include "openhd_spdlog.h"
#include "openhd_spdlog_include.h"
#include "openhd_spdlog_include.h"



// Telemetry ABI: never renumber an existing value. QOpenHD mirrors this table.
enum class WiFiCardType : int {
  OPENHD_RTL_88X2AU = 0,  // Supported
  OPENHD_RTL_88X2BU = 1,  // Supported
  OPENHD_RTL_88X2CU = 2,  // Supported
  OPENHD_RTL_88X2EU = 3,  // Supported
  // These are all unsupported, but might / might not work
  RTL_88X2AU = 4,  // right card, but wrong driver
  RTL_88X2BU = 5,  // right card, but wrong driver
  ATHEROS = 6,     // not supported anymore
  MT_7921u = 7,    // TODO add support
  RALINK = 8,
  INTEL = 9,
  BROADCOM = 10,
  OPENHD_RTL_8852BU = 11,  // testing phase
  OPENHD_EMULATED = 12,
  AIC = 13,
  QUALCOMM = 14,
  UNKNOWN = 15,
  // Non-monitor-mode Artosyn link pseudo card type for telemetry/UI display.
  ARTOSYN = 16,
  // Exact silicon identities selected for the Devourer userspace backend.
  DEVOURER_RTL8812A = 17,
  DEVOURER_RTL8821A = 18,
  DEVOURER_RTL8814A = 19,
  DEVOURER_RTL8821C = 20,
  DEVOURER_RTL8822B = 21,
  DEVOURER_RTL8822C = 22,
  DEVOURER_RTL8822E = 23,
  DEVOURER_RTL8733B = 24,
  DEVOURER_RTL8852B = 25,
  DEVOURER_RTL8852C = 26,
  DEVOURER_RTL8811A = 27
};

static_assert(static_cast<int>(WiFiCardType::OPENHD_RTL_88X2AU) == 0);
static_assert(static_cast<int>(WiFiCardType::ARTOSYN) == 16);
static_assert(static_cast<int>(WiFiCardType::DEVOURER_RTL8812A) == 17);
static_assert(static_cast<int>(WiFiCardType::DEVOURER_RTL8811A) == 27);

static constexpr uint8_t WIFI_CARD_SUB_TYPE_UNKNOWN = 0;
static constexpr uint8_t WIFI_CARD_SUB_TYPE_RTL8812AU_ASUS = 1;
static constexpr uint8_t WIFI_CARD_SUB_TYPE_RTL8812AU_X20 = 2;

static int wifi_card_type_to_int(WiFiCardType type) {
  return static_cast<int>(type);
}

// Local networking only. Devourer owns the radio adapters.
struct WiFiCard {
  std::string device_name;
  std::string mac;
  std::string driver_name;
};
#endif
