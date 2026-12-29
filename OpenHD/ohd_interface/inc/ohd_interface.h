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

#ifndef OPENHD_OPENHD_INTERFACE_H
#define OPENHD_OPENHD_INTERFACE_H

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ethernet_manager.h"
#include "networking_settings.h"
#include "openhd_action_handler.h"
#include "openhd_external_device.h"
#include "openhd_link.hpp"
#include "openhd_ncurses_ui.h"
#include "openhd_platform.h"
#include "openhd_profile.h"
#include "openhd_settings_imp.h"
#include "openhd_spdlog.h"
#include "usb_tether_listener.h"
#include "wifi_hotspot.h"

class WBLink;
class MicrohardLink;
class EthernetLink;
class LanPlatformAnnouncer;
class LteLink;
class MultiLink;
namespace openhd {
class WBLinkSettingsHolder;
}
#ifdef OHD_ENABLE_ARTOSYN
class ArtosynLink;
#endif

struct LinkControlRequest {
  std::optional<int> frequency_mhz;
  std::optional<int> channel_width_mhz;
  std::optional<int> mcs_index;
  std::optional<int> tx_power_mw;
  std::optional<int> tx_power_index;
  std::optional<int> tx_power_level;
  std::optional<std::string> interface_name;
};
/**
 * Takes care of everything networking related, like wifibroadcast, usb /
 * tethering / WiFi-hotspot usw. In openhd, there is an instance of this class
 * on both air and ground with partially similar, partially different
 * functionalities.
 */
class OHDInterface {
 public:
  /**
   * @param platform platform we are running on
   * @param profile air or ground
   * @param opt_action_handler r.n used to propagate rate control from wb_link
   * to ohd_video
   */
  explicit OHDInterface(OHDProfile profile, bool disable_wifi_hotspot = false);
  OHDInterface(const OHDInterface&) = delete;
  OHDInterface(const OHDInterface&&) = delete;
  ~OHDInterface();
  // Get all (mavlink) settings ohd_interface exposes on the air or ground unit,
  // respective
  std::vector<openhd::Setting> get_all_settings();
  // easy access without polluting the headers
  static void print_internal_fec_optimization_method();
  /**
   * Legacy password.txt handling is ignored in the community build.
   * Licensed builds enable premium video encryption features.
   * For licensing, contact license@openhdfpv.com.
   */
  static void generate_keys_from_pw_if_exists_and_delete();
  // Agnostic of the link, even though r.n we only have a wifibroadcast
  // implementation (but this might change).
  std::shared_ptr<OHDLink> get_link_handle();
  bool wave_session_failed() const {
    return m_wave_link && !m_wave_link->usage_tx_available();
  }
  // Whether we detected any functional primary link implementation
  // (WiFi/microhard/ethernet).
  bool has_primary_link() const;
  void populate_dashboard_status(openhd::ui::DashboardStatus& status) const;
  // Whether we have at least one real monitor-mode WiFi card (not emulated).
  bool has_real_monitor_mode_cards() const;
  // Human-readable list of discovered WiFi cards and their drivers.
  std::string describe_discovered_wifi_cards_with_drivers();
  std::string describe_wifibroadcast_cards_for_gui() const;
  // Apply live RF control settings (channel/bw/mcs/power).
  bool apply_link_control(const LinkControlRequest& request,
                          std::string* error);

 private:
  void apply_wifi_operating_mode();
  void refresh_discovered_wifi_cards();
  std::optional<WiFiCard> find_card_by_name(const std::string& name) const;
  bool is_monitor_mode_card(const std::string& name) const;
  std::optional<WiFiCard> get_configured_hotspot_card();
  std::optional<WiFiCard> get_configured_client_card();
  void recreate_wifi_hotspot_if_needed();
  void stop_wifi_client();
  bool start_wifi_client();
  std::string describe_wifi_interfaces();
  void update_wifi_hotspot_enable();
  void start_wb_recovery_supervisor();
  void stop_wb_recovery_supervisor();
  void request_wb_recovery();
  void wb_recovery_loop();
  void apply_link_policy();
  std::optional<std::vector<WiFiCard>> find_replugged_wb_cards();

 private:
  const OHDProfile m_profile;
  std::shared_ptr<spdlog::logger> m_console;
  std::shared_ptr<WBLink> m_wb_link;
  std::unique_ptr<openhd::WBLinkSettingsHolder> m_wb_settings_without_radio;
  std::shared_ptr<MicrohardLink> m_microhard_link;
#ifdef OHD_ENABLE_ARTOSYN
  std::shared_ptr<ArtosynLink> m_artosyn_link;
#endif
  std::unique_ptr<USBTetherListener> m_usb_tether_listener;
  std::unique_ptr<EthernetManager> m_ethernet_manager;
  std::unique_ptr<LanPlatformAnnouncer> m_lan_platform_announcer;
  std::unique_ptr<WifiHotspot> m_wifi_hotspot;
  std::shared_ptr<EthernetLink> m_ethernet_link;
  std::shared_ptr<LteLink> m_lte_link;
  std::shared_ptr<OHDLink> m_wave_link;
  std::shared_ptr<MultiLink> m_multi_link;
  std::vector<WiFiCard> m_monitor_mode_cards{};
  std::optional<WiFiCard> m_opt_hotspot_card = std::nullopt;
  std::vector<WiFiCard> m_discovered_wifi_cards{};
  std::string m_current_hotspot_card_name;
  std::string m_current_hotspot_ssid;
  std::string m_current_hotspot_password;
  std::string m_active_wifi_client_card;
  bool m_wifi_client_active = false;
  const bool m_disable_wifi_hotspot;
  NetworkingSettingsHolder m_nw_settings;
  std::thread m_wb_recovery_thread;
  std::mutex m_wb_recovery_mutex;
  std::condition_variable m_wb_recovery_changed;
  bool m_wb_recovery_requested = false;
  bool m_wb_recovery_shutdown = false;
  std::atomic<bool> m_wb_routing_enabled{true};
  std::atomic<bool> m_ethernet_routing_enabled{false};
  std::atomic<bool> m_enterprise_multi_link{false};
};

#endif  // OPENHD_OPENHD_INTERFACE_H
