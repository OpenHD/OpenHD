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

#ifndef OPENHD_OPENHD_OHD_TELEMETRY_SRC_INTERNAL_ONBOARDCOMPUTERSTATUSPROVIDER_H_
#define OPENHD_OPENHD_OHD_TELEMETRY_SRC_INTERNAL_ONBOARDCOMPUTERSTATUSPROVIDER_H_

#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "../mav_include.h"
#include "../battery/monitor.h"
#include <atomic>
#include "openhd_ground_details.hpp"
#include "openhd_platform.h"

/**
 * This class nicely hides away all the (nasty) reading of the onboard computer
 * status (clock speed, temperature,..) A status can be queried any time,
 * basically atomically.
 *
 * More info:
 * We need one thread for the CPU usage (workaround) and
 * for some reason, running all those vcgencmd's on rpi for figuring out the
 * current clock speed can also block for a significant amount of time
 * (significant enough that it is a bad idea to call them from the "main"
 * telemetry thread. This class decouples these data generation steps from the
 * main telemetry thread. We do not care about latency at all on these
 * statistics, so we can easily do those stats using a producer / consumer
 * pattern
 */
class OnboardComputerStatusProvider {
 public:
  /**
   * @param platform platform we are running on
   * @param enable : calculating cpu usage and more for whatever reason can use
   * a lot of CPU resources on its own
   * - disable for testing
   */
  explicit OnboardComputerStatusProvider(bool enable = true);
  ~OnboardComputerStatusProvider();
  // Thread-safe, should never block for a significant amount of time
  mavlink_onboard_computer_status_t get_current_status();

  // New thread-safe getters for the cleaner message types
  mavlink_openhd_core_status_t get_core_status();
  void set_battery_inputs(const openhd::battery::Inputs& inputs) {
    std::lock_guard<std::mutex> lock(m_new_status_mutex);
    m_battery_inputs = inputs;
  }
  mavlink_openhd_power_status_t get_power_status();
  mavlink_openhd_microhard_status_t get_microhard_status();

  // utility for OHDMainComponent,also thread-safe
  // Extradata: Kinda dirty, more info about the uart OpenHD air unit <-> FC
  struct ExtraUartInfo {
    int16_t fc_sys_id;
    uint8_t operating_mode;
  };
  // Modified to return a vector of messages instead of just one, so we can send
  // multiple messages
  std::vector<MavlinkMessage> get_current_status_as_mavlink_messages(
      uint8_t sys_id, uint8_t comp_id,
      const std::optional<ExtraUartInfo>& extra_uart);

  // Deprecated single message getter (keeps existing behavior but marks it
  // deprecated in comments)
  MavlinkMessage get_current_status_as_mavlink_message(
      uint8_t sys_id, uint8_t comp_id,
      const std::optional<ExtraUartInfo>& extra_uart);

 private:
  openhd::ground_details::Sampler m_details_sampler;
  openhd::ground_details::Payload m_details{};
  const bool m_enable;
  std::mutex m_curr_onboard_computer_status_mutex;
  mavlink_onboard_computer_status_t m_curr_onboard_computer_status{};

  // Mutex for the new status structs
  std::mutex m_new_status_mutex;
  mavlink_openhd_core_status_t m_core_status{};
  mavlink_openhd_power_status_t m_power_status{};
  mavlink_openhd_microhard_status_t m_microhard_status{};

  openhd::battery::Inputs m_battery_inputs;
  openhd::battery::Snapshot m_batteries;
  // One thread for calculating the CPU usage
  std::unique_ptr<std::thread> m_calculate_cpu_usage_thread;
  std::unique_ptr<std::thread> m_calculate_other_thread;
  std::atomic_bool terminate{false};
  // Note: we need to run this in its own thread, such that "top" can do its
  // magic over a longer duration
  void calculate_cpu_usage_until_terminate();
  // Extra thread for "the rest"
  void calculate_other_until_terminate();
};

#endif  // OPENHD_OPENHD_OHD_TELEMETRY_SRC_INTERNAL_ONBOARDCOMPUTERSTATUSPROVIDER_H_
