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

#ifndef OPENHD_OPENHD_OHD_TELEMETRY_SRC_ROUTING_MAVLINKCOMPONENT_H_
#define OPENHD_OPENHD_OHD_TELEMETRY_SRC_ROUTING_MAVLINKCOMPONENT_H_

#include <cassert>
#include <optional>
#include <utility>

#include "MavlinkSystem.hpp"
#include "mav_include.h"
#include "ohd_wire.h"

// A component has a (parent) sys id and its own component id (unique per
// system). It processes and/or creates mavlink messages.
class MavlinkComponent {
 public:
  MavlinkComponent(uint8_t sys_id, uint8_t comp_id,
                   std::optional<MAV_TYPE> mav_type = std::nullopt)
      : m_sys_id(sys_id), m_comp_id(comp_id), _mav_type(mav_type) {}
  virtual ~MavlinkComponent() = default;
  const uint8_t m_sys_id;
  const uint8_t m_comp_id;
  const std::optional<MAV_TYPE> _mav_type = std::nullopt;
  /**
   * Call this with any mavlink message received, the component can then decide
   * if he can use this message or not.
   * @return a list of mavlink messages that were created as a response.Empty
   * unless the given message needs a response.
   */
  virtual std::vector<MavlinkMessage> process_mavlink_messages(
      const std::vector<MavlinkMessage>& messages) = 0;
  /**
   * The parent should call this method in regular intervals and send out the
   * generated mavlink messages. This is for fire and forget messages. For
   * example, a component might return the heartbeat(s) here.
   */
  virtual std::vector<MavlinkMessage> generate_mavlink_messages() = 0;

 protected:
  // Convenient method to create a heartbeat, for use in the implementation
  [[nodiscard]] MavlinkMessage create_heartbeat() const {
    MavlinkMessage heartbeat;
    const MAV_TYPE mav_type =
        _mav_type.has_value() ? _mav_type.value() : MAV_TYPE_GENERIC;
    ohd_heartbeat(m_sys_id, m_comp_id, &heartbeat.m, mav_type);
    return heartbeat;
  }
};

#endif  // OPENHD_OPENHD_OHD_TELEMETRY_SRC_ROUTING_MAVLINKCOMPONENT_H_
