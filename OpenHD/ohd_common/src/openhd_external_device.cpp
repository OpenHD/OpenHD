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

#include "openhd_external_device.h"

#include "openhd_config.h"
#include "openhd_settings_directories.h"
#include "openhd_spdlog.h"
#include "openhd_util.h"

openhd::ExternalDeviceManager::ExternalDeviceManager() {
  // Here one can manually declare any IP addresses openhd should forward video
  // / telemetry to
  const auto config = openhd::load_config();
  for (const auto& ip : config.NW_MANUAL_FORWARDING_IPS) {
    if (OHDUtil::is_valid_ip(ip)) {
      m_manual_ips.push_back(ip);
    } else {
      openhd::log::get_default()->warn("[{}] is not a valid ip", ip);
    }
  }
  for (const auto& ip : m_manual_ips) {
    on_new_external_device(ExternalDevice{"manual", ip}, true);
  }
}

openhd::ExternalDeviceManager::~ExternalDeviceManager() {
  for (const auto& ip : m_manual_ips) {
    on_new_external_device(ExternalDevice{"manual", ip}, false);
  }
}

openhd::ExternalDeviceManager& openhd::ExternalDeviceManager::instance() {
  static openhd::ExternalDeviceManager instance;
  return instance;
}

void openhd::ExternalDeviceManager::on_new_external_device(
    const openhd::ExternalDevice& external_device, bool connected) {
  std::lock_guard<std::mutex> guard(m_ext_devices_lock);
  if (m_remove_all_called) return;
  openhd::log::get_default()->debug("Got {} {}", external_device.to_string(),
                                    connected);
  const auto id = external_device.create_identifier();
  const auto source = std::make_pair(external_device.discovered_by_mavlink_tcp_server,
                                     external_device.tag);
  auto notify = [&](const ExternalDevice& device, bool up) {
    for (auto& cb : m_callbacks) cb(device, up);
  };
  if (connected) {
    auto& sources = m_curr_ext_devices[id];
    const auto previous = sources.begin();
    if (!sources.emplace(source, external_device).second) return;
    if (sources.size() == 1) {
      openhd::log::log_via_mavlink(5, "External device connected");
      ++m_external_device_count;
      m_media.discover(id, external_device.tag == "manual");
      notify(external_device, true);
    } else if (previous->second.discovered_by_mavlink_tcp_server &&
               !external_device.discovered_by_mavlink_tcp_server) {
      // A USB or manual route became available after TCP discovery.
      notify(previous->second, false);
      notify(external_device, true);
    }
    return;
  }

  auto found = m_curr_ext_devices.find(id);
  if (found == m_curr_ext_devices.end()) return;
  auto& sources = found->second;
  if (!sources.erase(source)) return;
  if (sources.empty()) {
    openhd::log::get_default()->warn("External device disconnected");
    m_curr_ext_devices.erase(found);
    --m_external_device_count;
    m_media.disconnect(id);
    notify(external_device, false);
  } else if (!external_device.discovered_by_mavlink_tcp_server &&
             sources.begin()->second.discovered_by_mavlink_tcp_server) {
    // The last UDP route disappeared. Keep the TCP discovery source.
    notify(external_device, false);
    notify(sources.begin()->second, true);
  }
}

void openhd::ExternalDeviceManager::register_listener(
    openhd::EXTERNAL_DEVICE_CALLBACK cb) {
  std::lock_guard<std::mutex> guard(m_ext_devices_lock);
  // Notify the callback to register of any already connected devices
  for (const auto& [id, sources] : m_curr_ext_devices) {
    cb(sources.begin()->second, true);
  }
  m_callbacks.push_back(cb);
}

void openhd::ExternalDeviceManager::remove_all() {
  auto console = openhd::log::create_or_get("ExternalDeviceManager");
  console->debug("removing all devices - begin");
  std::lock_guard<std::mutex> guard(m_ext_devices_lock);
  for (auto& device_and_ip : m_curr_ext_devices) {
    const auto& external_device = device_and_ip.second.begin()->second;
    m_media.disconnect(device_and_ip.first);
    console->debug("Removing {}", external_device.to_string());
    for (auto& cb : m_callbacks) {
      cb(external_device, false);
    }
  }
  m_curr_ext_devices.clear();
  m_external_device_count = 0;
  m_remove_all_called = true;
  console->debug("removing all devices - end");
}

uint8_t openhd::ExternalDeviceManager::get_external_device_count() {
  return m_external_device_count;
}

std::string openhd::ExternalDevice::to_string() const {
  // return fmt::format("ExternalDevice {} [local:[{}]
  // remote:[{}]]",tag,local_network_ip,external_device_ip);
  return fmt::format("ExternalDevice {} remote:[{}]]", tag, external_device_ip);
}

bool openhd::ExternalDevice::is_valid() const {
  // return OHDUtil::is_valid_ip(local_network_ip) &&
  // OHDUtil::is_valid_ip(external_device_ip);
  return OHDUtil::is_valid_ip(external_device_ip);
}

std::string openhd::ExternalDevice::create_identifier() const {
  assert(is_valid());
  // return local_network_ip + "_" + external_device_ip;
  return external_device_ip;
}
