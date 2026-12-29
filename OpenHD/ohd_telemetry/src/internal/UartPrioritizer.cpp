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

#include "UartPrioritizer.h"

#include <algorithm>
#include <array>

bool UartPrioritizer::valid_priority_value(int value) {
  return value >= 0 && value <= 10;
}

int UartPrioritizer::determine_priority(const MavlinkMessage& message,
                                        const UartPriorityProfile& profile) {
  const auto& msg = message.m;
  if (msg.msgid == MAVLINK_MSG_ID_RC_CHANNELS_OVERRIDE ||
      msg.msgid == MAVLINK_MSG_ID_MANUAL_CONTROL ||
      msg.msgid == MAVLINK_MSG_ID_RC_CHANNELS) {
    return profile.rc_priority;
  }
  if (msg.sysid == OHD_SYS_ID_AIR || msg.sysid == OHD_SYS_ID_GROUND) {
    return profile.openhd_priority;
  }
  if (msg.sysid == profile.fc_sys_id || msg.sysid == OHD_SYS_ID_FC_BETAFLIGHT) {
    return profile.flight_controller_priority;
  }
  return profile.default_priority;
}

std::vector<MavlinkMessage> UartPrioritizer::sort_by_priority(
    const std::vector<MavlinkMessage>& messages,
    const UartPriorityProfile& profile) const {
  // Stable counting sort. The UART queue uses eleven priority levels.
  std::array<size_t, 11> offsets{};
  bool ordered = true;
  int previous = 11;
  for (const auto& message : messages) {
    const int priority = determine_priority(message, profile);
    if (!valid_priority_value(priority)) {
      // Preserve priority values from older, unvalidated settings.
      auto result = messages;
      for (auto& item : result)
        item.uart_priority = determine_priority(item, profile);
      std::stable_sort(result.begin(), result.end(),
                       [](const auto& a, const auto& b) {
                         return a.uart_priority > b.uart_priority;
                       });
      return result;
    }
    ordered &= priority <= previous;
    previous = priority;
    ++offsets[priority];
  }
  if (ordered) {
    auto result = messages;
    for (auto& item : result)
      item.uart_priority = determine_priority(item, profile);
    return result;
  }
  size_t next = 0;
  for (auto it = offsets.rbegin(); it != offsets.rend(); ++it) {
    const auto count = *it;
    *it = next;
    next += count;
  }
  std::vector<MavlinkMessage> result(messages.size());
  for (const auto& message : messages) {
    const int priority = determine_priority(message, profile);
    auto& item = result[offsets[priority]++];
    item = message;
    item.uart_priority = priority;
  }
  return result;
}
