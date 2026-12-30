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

#ifndef OPENHD_OPENHD_OHD_COMMON_OPENHD_EXTERNAL_DEVICE_H_
#define OPENHD_OPENHD_OHD_COMMON_OPENHD_EXTERNAL_DEVICE_H_

#include "openhd_media_subscriptions.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace openhd {

// This is how we handle "external" devices in regard to forwarding.
// 1) What are external device(s): A smartphone, tablet or similar connected via
// (WIFI,USB Tethering) to
//    the ground unit
// 2) How are these device(s) handled: Once detected (e.g. when a USB tethering
// connection is detected), find their IP adress,
//    then call the callback function with the ip and connected==true when new
//    device connected, as well as connected==false when this device disconnects
// 3) How are these device(s) detected: Right now in oh_interface by usb,
// ethernet listeners and in ohd_telemetry by the mavlink
//    tcp endpoint.

struct ExternalDevice {
  // Stable discovery source, e.g. usb0, manual or MAV TCP CLIENT
  std::string tag;
  // TODO I don't know exactly how to call this
  // This is the IP address the network this device is connected to has on the
  // local station E.g. If the external device sends a UDP packet to a specific
  // port to the local (ground) station, it will arrive at
  // local_network_ip::port. This is needed for mavlink, where we need to send
  // data from a "bound" UDP port, such that the GroundControl Application knows
  // where to send data to to be picked up by OpenHD
  // std::string local_network_ip;
  // This is the IP address of the external device itself, e.g. for a smartphone
  // connected via USB tethering, the IP of the smartphone (In the network where
  // it connects to the grund station)
  std::string external_device_ip;
  // Set to true if this device was discovered by someone connecting to the
  // mavlink TCP server - We have slightly different forwarding behaviour in
  // this case
  bool discovered_by_mavlink_tcp_server = false;
  // returns true if both IP addresses are valid
  [[nodiscard]] bool is_valid() const;
  // For when using a map of external device(s)
  [[nodiscard]] std::string create_identifier() const;
  [[nodiscard]] std::string to_string() const;
};

// connected=true: A new external device uniquely indexed by "IP address" has
// been detected. Media subscriptions are separate from discovery.
// connected=false: A connected device uniquely indexed by "IP address"
// disconnected - stop forwarding of ohd video and telemetry data.
typedef std::function<void(ExternalDevice external_device, bool connected)>
    EXTERNAL_DEVICE_CALLBACK;

class ExternalDeviceManager {
 public:
  ExternalDeviceManager();
  ~ExternalDeviceManager();
  // We only have one global instance to be accessed by all opehd modules (core,
  // telemetry,...)
  static ExternalDeviceManager& instance();
  /**
   * Thread-safe
   * Called every time someone (for example the usb tether listener) discovered
   * a new external device or detected that an external device has disconnected.
   */
  void on_new_external_device(const ExternalDevice& external_device,
                              bool connected);
  /**
   * Thread-safe
   * Register a listener that is called every time an external device is
   * discovered or lost. If devices are discovered before the cb is registered,
   * the cb is called for all the already connected devices.
   */
  void register_listener(EXTERNAL_DEVICE_CALLBACK cb);
  // This only exists to terminate openhd properly (which only happens in a test
  // environment)
  void remove_all();
  // The configured list is immutable after construction.
  const std::vector<std::string>& manual_ips() const { return m_manual_ips; }
  bool is_manual(const std::string& ip) const {
    return std::find(m_manual_ips.begin(), m_manual_ips.end(), ip) != m_manual_ips.end();
  }
  MediaSubscriptions& media() { return m_media; }
  // Lock-free
  // returns the n of connected 'external devices'
  uint8_t get_external_device_count();

 private:
  std::mutex m_ext_devices_lock;
  // Keep one logical destination per IP. A non-TCP source also needs
  // UDP telemetry, so it sorts before TCP-only discovery in each map.
  using Sources = std::map<std::pair<bool, std::string>, ExternalDevice>;
  std::map<std::string, Sources> m_curr_ext_devices;
  std::vector<EXTERNAL_DEVICE_CALLBACK> m_callbacks;
  std::vector<std::string> m_manual_ips;
  bool m_remove_all_called = false;
  std::atomic_uint8_t m_external_device_count = 0;
  MediaSubscriptions m_media;
};

}  // namespace openhd
#endif  // OPENHD_OPENHD_OHD_COMMON_OPENHD_EXTERNAL_DEVICE_H_
