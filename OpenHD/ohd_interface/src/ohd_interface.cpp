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

#include "ohd_interface.h"
#include "wave_link.h"
#include "wave_runtime.h"
#include <charconv>
#include <stdexcept>
#include <cstdlib>
#include <filesystem>
#include <wifi_client.h>

#include <algorithm>
#include <array>
#include <sstream>
#include <fstream>
#include <utility>

#include "config_paths.h"
#include "ethernet_link.h"
#include "lan_platform_announcer.h"
#include "lte_link.h"
#ifdef OHD_ENABLE_ARTOSYN
#include "artosyn_link.h"
#endif
#include "microhard_link.h"
#include "multi_link.h"
#include "openhd_config.h"
#include "openhd_global_constants.hpp"
#include "openhd_sock.h"
#include "openhd_image_release.h"
#include "openhd_util_filesystem.h"
#include "video_crypto.h"
// Helper function to execute a shell command and return the output
std::string exec(const std::string& cmd) {
  std::array<char, 128> buffer;
  std::string result;
  std::shared_ptr<FILE> pipe(popen(cmd.c_str(), "r"), pclose);
  if (!pipe) {
    throw std::runtime_error("popen() failed!");
  }
  while (fgets(buffer.data(), buffer.size(), pipe.get()) != nullptr) {
    result += buffer.data();
  }
  return result;
}

// Helper function to check if a Microhard device is present
bool is_microhard_device_present() {
  if (!OHDFilesystemUtil::exists(std::string(getConfigBasePath()) +
                                 "ethernet.txt")) {
    std::string output = exec("lsusb");
    return output.find("Microhard") != std::string::npos;
  }

  return false;
}

static bool local_hotspot_supported() {
  if (!OHDPlatform::instance().is_luckfox_pico()) return true;
  std::ifstream input("/proc/device-tree/model");
  std::string model;
  std::getline(input, model, '\0');
  return model.find("Luckfox Pico Ultra") == 0;
}

OHDInterface::OHDInterface(OHDProfile profile1, bool disable_wifi_hotspot)
    : m_profile(std::move(profile1)),
      m_disable_wifi_hotspot(disable_wifi_hotspot) {
  m_console = openhd::log::create_or_get("interface");
  assert(m_console);
  m_opt_hotspot_card = std::nullopt;
  const auto config = openhd::load_config();
  const bool ethernet_requested =
      OHDFilesystemUtil::exists(std::string(getConfigBasePath()) + "ethernet.txt");
  m_ethernet_routing_enabled = !config.DISABLE_ETHERNET_LINK || ethernet_requested;
  m_enterprise_multi_link =
      m_nw_settings.get_settings().enterprise_multi_link &&
      openhd::enterprise_multilink_allowed(m_profile.is_air);
  openhd::LinkActionHandler::instance().set_primary_link_type(
      openhd::LinkActionHandler::PRIMARY_LINK_NONE);
  m_multi_link = std::make_shared<MultiLink>();

  // Explicit selection owns the route. Never fall back to another transport
  // if the protected service is unavailable.
  if (const char* name = std::getenv("OPENHD_WAVE_SOCKET"); name && *name) {
    auto link = std::make_shared<WaveLink>(name, m_profile.is_air);
    const char* role = std::getenv("WAVE_ROLE");
    bool passive = role && std::string_view(role) == "passive";
    auto store = std::make_shared<wave::Store>(
        openhd::get_interface_settings_directory() +
        (m_profile.is_air ? "wave_air.json"
         : passive        ? "wave_passive.json"
                          : "wave_ground.json"));
    if (const char* ctl = std::getenv("OPENHD_WAVE_RUNTIME");
        ctl && std::string_view(ctl) == "1") {
      auto number = [](const char* key) {
        const auto text = std::getenv(key);
        if (!text) throw std::invalid_argument(key);
        return std::stoi(text);
      };
      const auto channels = std::getenv("WAVE_CHANNELS");
      m_wave_runtime = std::make_shared<wave::Runtime>(
          m_profile.is_air ? wave::Channel::Air
          : passive        ? wave::Channel::Passive
                           : wave::Channel::Ground,
          number("WAVE_CHANNEL"), number("WAVE_OFFSET"),
          number("WAVE_POWER_INDEX"), channels ? channels : "", store);
      if (!m_wave_runtime->start(link))
        throw std::runtime_error("Devourer runtime control unavailable");
    }
    m_wave_link = link;
    m_multi_link->add_link("WAVE", link);
    // Only the owner can supply a tested ceiling for the fixed RF profile.
    if (const char* cap = std::getenv("OPENHD_WAVE_MAX_KBITS");
        m_profile.is_air && cap && *cap) {
      const auto end = cap + std::char_traits<char>::length(cap);
      unsigned limit = 0;
      auto parsed = std::from_chars(cap, end, limit);
      if (parsed.ec != std::errc{} || parsed.ptr != end || limit < 1000 ||
          limit > openhd::bandwidth::kMaximumEncoderPoolKbits)
        throw std::invalid_argument("invalid OPENHD_WAVE_MAX_KBITS");
      link->start_smartlink(1000, limit, [](uint32_t rate) {
        auto& actions = openhd::LinkActionHandler::instance();
        openhd::LinkActionHandler::LinkBitrateInformation info{};
        info.transport = openhd::bandwidth::Transport::Wave;
        info.recommended_encoder_bitrate_kbits = int(rate);
        info.dynamic_enabled = actions.video_auto_bitrate_enabled();
        actions.action_request_bitrate_change_handle(info);
      }, [] { return openhd::LinkActionHandler::instance().video_auto_bitrate_enabled(); });
    }
    // Restore overrides even on an installation without telemetry.
    wave::append_settings(m_wave_settings, link->radio_controls(), store);
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_WAVE);
    return;
  }

  // SysUtils activates WireGuard before OpenHD starts and only exposes the
  // non-secret routing metadata. LTE is an independent MultiLink transport.
  if (const auto settings = openhd::request_sysutil_settings();
      settings && settings->lte_configured && settings->lte_active &&
      !settings->lte_device_id.empty() &&
      !settings->lte_fleetcontrol_address.empty()) {
    LteLinkConfig lte_config{settings->lte_device_id,
                             settings->lte_fleetcontrol_address,
                             settings->lte_video_port,
                             settings->lte_video2_port,
                             settings->lte_telemetry_port, m_profile.is_air};
    m_lte_link = std::make_shared<LteLink>(std::move(lte_config));
    m_multi_link->add_link("LTE", m_lte_link);
  }

#ifdef OHD_ENABLE_ARTOSYN
  if (ArtosynLink::probe()) {
    m_artosyn_link = std::make_shared<ArtosynLink>(m_profile);
    m_multi_link->add_link("ARTOSYN", m_artosyn_link);
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_ARTOSYN);
    m_console->warn("artosyn found");
    // ArtLink owns the baseband. The VRX's separate RTL8188FU is for the
    // local AP only. Skip monitor-mode probing and NetworkManager entirely.
    if (m_profile.is_ground() &&
        OHDFilesystemUtil::exists("/run/vrx-hotspot.interface")) {
      std::ifstream input("/run/vrx-hotspot.interface");
      WiFiCard local{};
      if (input >> local.device_name && local.device_name == "vrxwifi0") {
        local.driver_name = "RTL8189FU";
        m_opt_hotspot_card = local;
        apply_wifi_operating_mode();
        openhd::ArmingStateHelper::instance().register_listener(
            "ohd_interface_wfi", [this](bool) { update_wifi_hotspot_enable(); });
      }
    }
    apply_link_policy();
    return;
  }
  m_console->warn(
      "Artosyn probe did not select ArtosynLink, continuing with "
      "ethernet/microhard discovery.");
#endif

  if (ethernet_requested) {
    m_ethernet_link = std::make_shared<EthernetLink>(m_profile);
    m_multi_link->add_link("ETHERNET", m_ethernet_link);
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_ETHERNET);
    m_console->warn("Configured Ethernet link enabled");
  }

  if (is_microhard_device_present()) {
    m_microhard_link = std::make_shared<MicrohardLink>(m_profile);
    m_multi_link->add_link("MICROHARD", m_microhard_link);
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_MICROHARD);
    m_console->warn("mc found");
  }

  refresh_discovered_wifi_cards();
  if (!config.WIFI_WIFI_HOTSPOT_CARD.empty()) {
    m_opt_hotspot_card = find_card_by_name(config.WIFI_WIFI_HOTSPOT_CARD);
  } else if (config.WIFI_ENABLE_AUTODETECT && !m_discovered_wifi_cards.empty()) {
    m_opt_hotspot_card = m_discovered_wifi_cards.front();
  }
  if (m_ethernet_routing_enabled && !m_ethernet_link && !m_microhard_link) {
    m_ethernet_link = std::make_shared<EthernetLink>(m_profile, true);
    m_multi_link->add_link("ETHERNET", m_ethernet_link);
  }
  // The USB tethering listener is always enabled on ground - it doesn't
  // interfere with anything
  if (m_profile.is_ground()) {
    // The USB tethering listener is always enabled on ground - it doesn't
    // interfere with anything
    m_usb_tether_listener = std::make_unique<USBTetherListener>();
  }
  // Ground Ethernet port management is independent of the Air/Ground link.
  if (m_profile.is_ground()) {
    m_ethernet_manager = std::make_unique<EthernetManager>();
    m_ethernet_manager->async_initialize(
        m_nw_settings.get_settings().ethernet_operating_mode);
  }

  m_lan_platform_announcer =
      std::make_unique<LanPlatformAnnouncer>(m_profile.is_air);

  // use config defaults if user still relies on legacy WIFI_LOCAL_NETWORK
  if (config.WIFI_LOCAL_NETWORK_ENABLE) {
    auto& settings = m_nw_settings.unsafe_get_settings();
    if (settings.wifi_client_ssid.empty()) {
      settings.wifi_client_ssid = config.WIFI_LOCAL_NETWORK_SSID;
    }
    if (settings.wifi_client_password.empty()) {
      settings.wifi_client_password = config.WIFI_LOCAL_NETWORK_PASSWORD;
    }
    if (settings.wifi_client_interface.empty() && m_opt_hotspot_card) {
      settings.wifi_client_interface = m_opt_hotspot_card->device_name;
    }
    if (!is_valid_wifi_operating_mode(settings.wifi_operating_mode) ||
        settings.wifi_operating_mode == WIFI_MODE_HOTSPOT) {
      settings.wifi_operating_mode = WIFI_MODE_CLIENT;
    }
    m_nw_settings.persist();
  }

  apply_wifi_operating_mode();

  // automatically disable Wi-Fi hotspot if FC is armed
  auto cb = [this](bool /*armed*/) { update_wifi_hotspot_enable(); };
  openhd::ArmingStateHelper::instance().register_listener("ohd_interface_wfi",
                                                          cb);
  apply_link_policy();
  m_console->debug("OHDInterface::created");
}

void OHDInterface::apply_link_policy() {
  if (!m_multi_link) return;
  // UART telemetry is managed separately from these video/data transports.
  std::string selected;
  if (!m_enterprise_multi_link) {
    if (m_wave_link) selected = "WAVE";
    else if (m_microhard_link) selected = "MICROHARD";
#ifdef OHD_ENABLE_ARTOSYN
    else if (m_artosyn_link) selected = "ARTOSYN";
#endif
    else if (m_ethernet_link && m_ethernet_routing_enabled) selected = "ETHERNET";
    else if (m_lte_link) selected = "LTE";
  }
  const auto route = [this, &selected](const char* name,
                                        const std::shared_ptr<OHDLink>& link,
                                        bool enabled) {
    if (!link) return;
    if (enabled && (m_enterprise_multi_link || selected == name)) {
      m_multi_link->add_link(name, link);
    } else {
      m_multi_link->remove_link(link);
    }
  };
  route("WAVE", m_wave_link, true);
  route("MICROHARD", m_microhard_link, true);
#ifdef OHD_ENABLE_ARTOSYN
  route("ARTOSYN", m_artosyn_link, true);
#endif
  route("ETHERNET", m_ethernet_link, m_ethernet_routing_enabled);
  route("LTE", m_lte_link, true);
  if (m_wave_link) {
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_WAVE);
  } else if (m_microhard_link) {
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_MICROHARD);
#ifdef OHD_ENABLE_ARTOSYN
  } else if (m_artosyn_link) {
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_ARTOSYN);
#endif
  } else if (m_ethernet_link && m_ethernet_routing_enabled) {
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_ETHERNET);
  } else if (m_lte_link) {
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_LTE);
  } else {
    openhd::LinkActionHandler::instance().set_primary_link_type(
        openhd::LinkActionHandler::PRIMARY_LINK_NONE);
  }
}

OHDInterface::~OHDInterface() {
  if (!m_wave_link)
    openhd::ArmingStateHelper::instance().unregister_listener("ohd_interface_wfi");
  m_lan_platform_announcer.reset();
  stop_wifi_client();
  m_wifi_hotspot = nullptr;
  // Disconnect callbacks first, then stop endpoint threads while the stable
  // facade and its callback gate are still alive.
  if (m_multi_link) m_multi_link->clear_links();
  m_wave_runtime.reset();
  m_wave_link.reset();
  m_ethernet_link = nullptr;
  m_microhard_link = nullptr;
#ifdef OHD_ENABLE_ARTOSYN
  m_artosyn_link = nullptr;
#endif
  m_multi_link = nullptr;
  if (m_ethernet_manager) {
    m_ethernet_manager->stop();
    m_ethernet_manager = nullptr;
  }
}

void OHDInterface::refresh_discovered_wifi_cards() {
  namespace fs = std::filesystem;
  m_discovered_wifi_cards.clear();
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator("/sys/class/net", ec)) {
    const auto& path = entry.path();
    if (!fs::exists(path / "phy80211", ec) && !fs::exists(path / "wireless", ec)) continue;
    WiFiCard card{};
    card.device_name = path.filename().string();
    card.driver_name = fs::read_symlink(path / "device/driver", ec).filename().string();
    std::ifstream(path / "address") >> card.mac;
    m_discovered_wifi_cards.push_back(std::move(card));
  }
  std::sort(m_discovered_wifi_cards.begin(), m_discovered_wifi_cards.end(),
            [](const auto& a, const auto& b) { return a.device_name < b.device_name; });
}

std::optional<WiFiCard> OHDInterface::find_card_by_name(
    const std::string& name) const {
  auto it = std::find_if(
      m_discovered_wifi_cards.begin(), m_discovered_wifi_cards.end(),
      [&name](const auto& card) { return card.device_name == name; });
  if (it != m_discovered_wifi_cards.end()) {
    return *it;
  }
  if (m_opt_hotspot_card && m_opt_hotspot_card->device_name == name) {
    return m_opt_hotspot_card;
  }
  return std::nullopt;
}

std::optional<WiFiCard> OHDInterface::get_configured_hotspot_card() {
  if (!local_hotspot_supported()) return std::nullopt;
  const auto settings = m_nw_settings.get_settings();
  std::string target = settings.wifi_hotspot_interface_override;
  if (target.empty() && m_opt_hotspot_card) {
    target = m_opt_hotspot_card->device_name;
  }
  if (target.empty()) return std::nullopt;
  auto card_opt = find_card_by_name(target);
  if (!card_opt.has_value()) {
    m_console->warn("Requested hotspot interface {} not present", target);
    return std::nullopt;
  }
  if (OHDPlatform::instance().is_luckfox_pico() && card_opt->driver_name != "aicwf_sdio") {
    m_console->warn("Pico hotspot is reserved for the Ultra onboard SDIO radio");
    return std::nullopt;
  }
  return card_opt;
}

std::optional<WiFiCard> OHDInterface::get_configured_client_card() {
  const auto settings = m_nw_settings.get_settings();
  std::string target = settings.wifi_client_interface;
  if (target.empty() && !settings.wifi_hotspot_interface_override.empty()) {
    target = settings.wifi_hotspot_interface_override;
  }
  if (target.empty() && m_opt_hotspot_card) {
    target = m_opt_hotspot_card->device_name;
  }
  if (target.empty()) return std::nullopt;
  auto card_opt = find_card_by_name(target);
  if (!card_opt.has_value()) {
    m_console->warn("Requested client interface {} not present", target);
    return std::nullopt;
  }
  return card_opt;
}

void OHDInterface::recreate_wifi_hotspot_if_needed() {
  if (m_disable_wifi_hotspot) {
    m_wifi_hotspot = nullptr;
    m_current_hotspot_card_name.clear();
    return;
  }
  const auto settings = m_nw_settings.get_settings();
  const auto hotspot_card = get_configured_hotspot_card();
  if (!hotspot_card.has_value()) {
    m_wifi_hotspot = nullptr;
    m_current_hotspot_card_name.clear();
    return;
  }
  const bool hotspot_settings_changed =
      settings.wifi_hotspot_ssid != m_current_hotspot_ssid ||
      settings.wifi_hotspot_password != m_current_hotspot_password;
  if (hotspot_settings_changed) {
    m_wifi_hotspot = nullptr;
    m_current_hotspot_card_name.clear();
  }
  if (m_wifi_hotspot &&
      hotspot_card->device_name == m_current_hotspot_card_name) {
    return;
  }
  m_wifi_hotspot = std::make_unique<WifiHotspot>(
      m_profile, hotspot_card.value(),
      settings.wifi_hotspot_ssid, settings.wifi_hotspot_password);
  m_current_hotspot_card_name = hotspot_card->device_name;
  m_current_hotspot_ssid = settings.wifi_hotspot_ssid;
  m_current_hotspot_password = settings.wifi_hotspot_password;
}

void OHDInterface::stop_wifi_client() {
  if (!m_wifi_client_active) return;
  WiFiClient::disconnect(m_console);
  m_wifi_client_active = false;
  m_active_wifi_client_card.clear();
}

bool OHDInterface::start_wifi_client() {
  const auto settings = m_nw_settings.get_settings();
  auto card_opt = get_configured_client_card();
  if (!card_opt.has_value()) {
    m_console->warn("No wifi card available for wifi client mode");
    m_wifi_client_active = false;
    m_active_wifi_client_card.clear();
    return false;
  }
  const bool success =
      WiFiClient::connect(card_opt->device_name, settings.wifi_client_ssid,
                          settings.wifi_client_password, m_console);
  m_wifi_client_active = success;
  m_active_wifi_client_card = success ? card_opt->device_name : "";
  return success;
}

std::string OHDInterface::describe_wifi_interfaces() {
  refresh_discovered_wifi_cards();
  if (m_discovered_wifi_cards.empty()) return "none";
  std::stringstream ss;
  for (size_t i = 0; i < m_discovered_wifi_cards.size(); ++i) {
    const auto& card = m_discovered_wifi_cards.at(i);
    std::string role = "idle";
    if (card.device_name == m_current_hotspot_card_name) {
      role = "hotspot";
    } else if (card.device_name == m_active_wifi_client_card) {
      role = "client";
    }
    if (i > 0) ss << ",";
    ss << fmt::format("{}({},{})", card.device_name,
                      card.driver_name, role);
  }
  return ss.str();
}

void OHDInterface::apply_wifi_operating_mode() {
  refresh_discovered_wifi_cards();
  auto settings = m_nw_settings.get_settings();
  if (!is_valid_wifi_operating_mode(settings.wifi_operating_mode)) {
    m_console->warn("Invalid wifi operating mode {}, defaulting to hotspot",
                    settings.wifi_operating_mode);
    m_nw_settings.unsafe_get_settings().wifi_operating_mode = WIFI_MODE_HOTSPOT;
    m_nw_settings.persist();
    settings = m_nw_settings.get_settings();
  }
  if (settings.wifi_operating_mode == WIFI_MODE_CLIENT) {
    m_wifi_hotspot = nullptr;
    m_current_hotspot_card_name.clear();
    stop_wifi_client();
    start_wifi_client();
    update_wifi_hotspot_enable();
    return;
  }
  stop_wifi_client();
  if (settings.wifi_operating_mode == WIFI_MODE_HOTSPOT) {
    recreate_wifi_hotspot_if_needed();
  } else {
    m_wifi_hotspot = nullptr;
    m_current_hotspot_card_name.clear();
  }
  update_wifi_hotspot_enable();
}

std::vector<openhd::Setting> OHDInterface::get_all_settings() {
  std::vector<openhd::Setting> ret;
  m_console->debug("get all settings");
  if (m_wave_link) {
    ret = m_wave_settings;
    if (m_wave_runtime) {
      m_wave_runtime->append(ret, m_wave_runtime);
    } else {
      for (auto pair : {std::pair{"WAVE_CHANNEL", "WAVE_CHANNEL"},
                        std::pair{"WAVE_PWR_IDX", "WAVE_POWER_INDEX"}}) {
        if (const char* value = std::getenv(pair.second))
          ret.push_back(
              openhd::create_read_only_int(pair.first, std::atoi(value)));
      }
    }
  }
  if (m_microhard_link) {
    auto settings = m_microhard_link->get_all_settings();
    OHDUtil::vec_append(ret, settings);
  }
#ifdef OHD_ENABLE_ARTOSYN
  if (m_artosyn_link) {
    auto settings = m_artosyn_link->get_all_settings();
    OHDUtil::vec_append(ret, settings);
  }
#endif
  const auto settings = m_nw_settings.get_settings();
  const bool enterprise_allowed =
      openhd::enterprise_multilink_allowed(m_profile.is_air);
  ret.push_back(openhd::create_read_only_int(
      "MULTI_LINK_CAP", enterprise_allowed ? 1 : 0));
  auto cb_multi_link = [this](std::string, int value) {
    if (value != 0 && value != 1) return false;
    if (value == 1 &&
        !openhd::enterprise_multilink_allowed(m_profile.is_air)) return false;
    m_enterprise_multi_link = value == 1;
    m_nw_settings.unsafe_get_settings().enterprise_multi_link =
        m_enterprise_multi_link;
    m_nw_settings.persist();
    apply_link_policy();
    return true;
  };
  ret.push_back(openhd::Setting{
      "MULTI_LINK_EN",
      openhd::IntSetting{m_enterprise_multi_link ? 1 : 0, cb_multi_link}});
  auto cb_wifi_mode = [this](std::string, int value) {
    if (!is_valid_wifi_operating_mode(value)) return false;
    if (value == WIFI_MODE_HOTSPOT && !local_hotspot_supported()) return false;
    m_nw_settings.unsafe_get_settings().wifi_operating_mode = value;
    m_nw_settings.persist();
    apply_wifi_operating_mode();
    return true;
  };
  ret.push_back(openhd::Setting{
      "WIFI_MODE",
      openhd::IntSetting{settings.wifi_operating_mode, cb_wifi_mode}});
  ret.push_back(openhd::create_read_only_string("WIFI_IFACES",
                                                describe_wifi_interfaces()));
  auto get_primary_link = [this]() -> std::string {
#ifdef OHD_ENABLE_ARTOSYN
    if (m_artosyn_link) {
      return "ARTOSYN";
    }
#endif
    if (m_wave_link) return "WAVE";
    if (m_microhard_link) {
      return "MICROHARD";
    }
    if (m_ethernet_link) {
      return "ETHERNET";
    }
    return "NONE";
  };
  ret.push_back(
      openhd::create_read_only_string("PRIMARY_LINK", get_primary_link()));
  openhd::append_image_release_param(ret, openhd::IMAGE_RELEASE_FILE);
  std::string active_links;
  if (m_multi_link) {
    for (const auto& name : m_multi_link->link_names()) {
      if (!active_links.empty()) active_links += "+";
      active_links += name;
    }
  }
  if (active_links.empty()) active_links = "NONE";
  ret.push_back(
      openhd::create_read_only_string("ACTIVE_LINKS", active_links));
  if (local_hotspot_supported()) {
    auto cb_wifi_hotspot_mode = [this](std::string, int value) {
      if (!is_valid_wifi_hotspot_mode(value)) return false;
      m_nw_settings.unsafe_get_settings().wifi_hotspot_mode = value;
      m_nw_settings.persist();
      update_wifi_hotspot_enable();
      return true;
    };
    ret.push_back(openhd::Setting{
        "WIFI_HOTSPOT_E",
        openhd::IntSetting{settings.wifi_hotspot_mode, cb_wifi_hotspot_mode}});
    auto cb_hotspot_iface = [this](std::string, std::string value) {
      m_nw_settings.unsafe_get_settings().wifi_hotspot_interface_override = value;
      m_nw_settings.persist();
      apply_wifi_operating_mode();
      return true;
    };
    ret.push_back(openhd::Setting{
        "WIFI_HS_IFACE",
        openhd::StringSetting{settings.wifi_hotspot_interface_override,
                              cb_hotspot_iface}});
    auto cb_hotspot_ssid = [this](std::string, std::string value) {
      m_nw_settings.unsafe_get_settings().wifi_hotspot_ssid = value;
      m_nw_settings.persist();
      if (m_nw_settings.get_settings().wifi_operating_mode == WIFI_MODE_HOTSPOT) {
        recreate_wifi_hotspot_if_needed();
        update_wifi_hotspot_enable();
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        "WIFI_HS_SSID",
        openhd::StringSetting{settings.wifi_hotspot_ssid, cb_hotspot_ssid}});
    auto cb_hotspot_pw = [this](std::string, std::string value) {
      m_nw_settings.unsafe_get_settings().wifi_hotspot_password = value;
      m_nw_settings.persist();
      if (m_nw_settings.get_settings().wifi_operating_mode == WIFI_MODE_HOTSPOT) {
        recreate_wifi_hotspot_if_needed();
        update_wifi_hotspot_enable();
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        "WIFI_HS_PW",
        openhd::StringSetting{settings.wifi_hotspot_password, cb_hotspot_pw}});
  }
  auto cb_client_iface = [this](std::string, std::string value) {
    m_nw_settings.unsafe_get_settings().wifi_client_interface = value;
    m_nw_settings.persist();
    apply_wifi_operating_mode();
    return true;
  };
  ret.push_back(openhd::Setting{
      "WIFI_CL_IFACE",
      openhd::StringSetting{settings.wifi_client_interface, cb_client_iface}});
  auto cb_client_ssid = [this](std::string, std::string value) {
    m_nw_settings.unsafe_get_settings().wifi_client_ssid = value;
    m_nw_settings.persist();
    apply_wifi_operating_mode();
    return true;
  };
  ret.push_back(openhd::Setting{
      "WIFI_CL_SSID",
      openhd::StringSetting{settings.wifi_client_ssid, cb_client_ssid}});
  auto cb_client_pw = [this](std::string, std::string value) {
    m_nw_settings.unsafe_get_settings().wifi_client_password = value;
    m_nw_settings.persist();
    apply_wifi_operating_mode();
    return true;
  };
  ret.push_back(openhd::Setting{
      "WIFI_CL_PW",
      openhd::StringSetting{settings.wifi_client_password, cb_client_pw}});
  if (m_profile.is_ground()) {
    auto cb_ethernet_routing = [this](std::string, int value) {
      if (value != 0 && value != 1) return false;
      if (!m_multi_link) return false;
      if (value == 1 && !m_enterprise_multi_link && m_wave_link) return false;
      if (m_ethernet_routing_enabled == (value != 0)) return true;
      if (value == 1 && !m_ethernet_link) {
        m_ethernet_link = std::make_shared<EthernetLink>(m_profile, true);
      }
      if (value == 0) {
        if (m_ethernet_link) m_multi_link->remove_link(m_ethernet_link);
      } else {
        m_multi_link->add_link("ETHERNET", m_ethernet_link);
      }
      m_ethernet_routing_enabled = value != 0;
      apply_link_policy();
      return true;
    };
    ret.push_back(openhd::Setting{
        "ETH_LINK_EN", openhd::IntSetting{m_ethernet_routing_enabled ? 1 : 0,
                                         cb_ethernet_routing}});
    auto cb_ethernet = [this](std::string, int value) {
      m_nw_settings.unsafe_get_settings().ethernet_operating_mode = value;
      m_nw_settings.persist();
      // Change requires reboot
      return true;
    };
    ret.push_back(openhd::Setting{
        "ETHERNET",
        openhd::IntSetting{settings.ethernet_operating_mode, cb_ethernet}});
  }
  openhd::validate_provided_ids(ret);
  return ret;
}

std::shared_ptr<OHDLink> OHDInterface::get_link_handle() {
  return m_multi_link && m_multi_link->link_count() > 0 ? m_multi_link
                                                        : nullptr;
}

void OHDInterface::wait_for_wave_disconnect(std::chrono::milliseconds timeout) const {
  if (m_wave_link) {
    m_wave_link->wait_for_disconnect(timeout);
  } else {
    std::this_thread::sleep_for(timeout);
  }
}

const char* OHDInterface::wave_session_failure() const {
  return wave::session_failure(m_wave_link.get(), m_wave_runtime.get());
}

bool OHDInterface::has_primary_link() const {
  return m_multi_link && m_multi_link->link_count() > 0;
}

void OHDInterface::populate_dashboard_status(openhd::ui::DashboardStatus& status) const {
  // Startup inventory only: configured transports are not proof of a live peer.
  status.links[0] = m_wave_link ? "Configured" : "Not found";
#ifdef OHD_ENABLE_ARTOSYN
  status.links[1] = m_artosyn_link ? "Configured" : "Not found";
#else
  status.links[1] = "Not built";
#endif
  status.links[2] = m_microhard_link ? "Configured" : "Not found";
  status.links[3] = m_ethernet_link ? "Configured" : "Disabled";
  status.links[4] = m_lte_link ? "Configured" : "Disabled";
  status.wifi = m_wave_link ? "Devourer" : "Not configured";
}

void OHDInterface::update_wifi_hotspot_enable() {
  auto& action_handler = openhd::LinkActionHandler::instance();
  const auto& settings = m_nw_settings.get_settings();
  if (m_disable_wifi_hotspot &&
      settings.wifi_operating_mode == WIFI_MODE_HOTSPOT) {
    action_handler.m_wifi_hotspot_state = 0;
    action_handler.m_wifi_hotspot_frequency = 0;
    return;
  }
  if (settings.wifi_operating_mode == WIFI_MODE_OFF) {
    if (m_wifi_hotspot) {
      m_wifi_hotspot->set_enabled_async(false);
    }
    action_handler.m_wifi_hotspot_state = m_wifi_hotspot ? 1 : 0;
    action_handler.m_wifi_hotspot_frequency = 0;
    return;
  }
  if (settings.wifi_operating_mode == WIFI_MODE_CLIENT) {
    action_handler.m_wifi_hotspot_state = m_wifi_client_active ? 2 : 1;
    action_handler.m_wifi_hotspot_frequency = 0;
    return;
  }
  if (!m_wifi_hotspot) {
    action_handler.m_wifi_hotspot_state = 0;
    action_handler.m_wifi_hotspot_frequency = 0;
    return;
  }
  bool enable_wifi_hotspot = false;
  if (settings.wifi_hotspot_mode == WIFI_HOTSPOT_AUTO) {
    bool is_armed = openhd::ArmingStateHelper::instance().is_currently_armed();
    enable_wifi_hotspot = !is_armed;
  } else if (settings.wifi_hotspot_mode == WIFI_HOTSPOT_ALWAYS_OFF) {
    enable_wifi_hotspot = false;
  } else if (settings.wifi_hotspot_mode == WIFI_HOTSPOT_ALWAYS_ON) {
    enable_wifi_hotspot = true;
  } else {
    m_console->warn("Invalid wifi hotspot mode");
    enable_wifi_hotspot = false;
  }
  // Publish enabled only after the asynchronous backend confirms startup.
  const bool hotspot_started = m_wifi_hotspot->is_started();
  action_handler.m_wifi_hotspot_state = hotspot_started ? 2 : 1;
  action_handler.m_wifi_hotspot_frequency = hotspot_started ? m_wifi_hotspot->get_frequency() : 0;
  m_wifi_hotspot->set_enabled_async(enable_wifi_hotspot);
}
