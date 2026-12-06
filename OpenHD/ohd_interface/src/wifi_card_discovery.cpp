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

#include "wifi_card_discovery.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <list>
#include <regex>
#include <thread>
#ifdef OHD_ENABLE_DEVOURER
#include <libusb-1.0/libusb.h>
#include "devourer_usb_device_probe.h"
#endif

#include "config_paths.h"
#include "openhd_sock.h"
#include "openhd_spdlog.h"
#include "openhd_util.h"
#include "openhd_util_filesystem.h"
#include "wifi_card.h"
#include "wifi_command_helper.h"

static bool is_realtek_card(const WiFiCard& card);

static WiFiCardType driver_to_wifi_card_type(const std::string& driver_name) {
  // The fully supported card(s)
  if (OHDUtil::equal_after_uppercase(driver_name, "rtl88xxau_ohd")) {
    return WiFiCardType::OPENHD_RTL_88X2AU;
  }
  if (OHDUtil::equal_after_uppercase(driver_name, "rtl88x2au_ohd")) {
    return WiFiCardType::OPENHD_RTL_88X2CU;
  }
  if (OHDUtil::equal_after_uppercase(driver_name, "rtl88x2bu_ohd")) {
    // NOTE: "rtw_8822bu" is the bad kernel driver which is fucking horrible.
    return WiFiCardType::OPENHD_RTL_88X2BU;
  }
  // Experimental, not fully working card(s)
  if (OHDUtil::equal_after_uppercase(driver_name, "rtl88x2eu_ohd")) {
    return WiFiCardType::OPENHD_RTL_88X2EU;
  }
  if (OHDUtil::equal_after_uppercase(driver_name, "cnss_pci")) {
    return WiFiCardType::QUALCOMM;
  }
  // The not supported, but maybe sometime in the future working card(s)
  if (OHDUtil::equal_after_uppercase(driver_name, "rtl8852bu_ohd")) {
    // NOTE: "rtw_8822bu" is the bad kernel driver which is fucking horrible.
    return WiFiCardType::OPENHD_RTL_8852BU;
  }
  if (OHDUtil::equal_after_uppercase(driver_name, "rtl88x2cu_ohd")) {
    // NOTE: "rtw_8822cu" is the bad kernel driver which is fucking horrible.
    return WiFiCardType::OPENHD_RTL_88X2CU;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "ath9k")) {
    return WiFiCardType::ATHEROS;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "rt2800usb")) {
    return WiFiCardType::RALINK;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "iwlwifi")) {
    return WiFiCardType::INTEL;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "brcmfmac")) {
    return WiFiCardType::BROADCOM;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "bcmsdh_sdmmc")) {
    return WiFiCardType::BROADCOM;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "aicwf_sdio")) {
    return WiFiCardType::AIC;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "88xxau")) {
    return WiFiCardType::RTL_88X2AU;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "rtw_8822bu")) {
    // NOTE: "rtw_8822bu" is the bad kernel driver which doesn't support monitor
    // mode
    return WiFiCardType::RTL_88X2BU;
  }
  if (OHDUtil::contains_after_uppercase(driver_name, "mt7921u")) {
    return WiFiCardType::MT_7921u;
  }
  return WiFiCardType::UNKNOWN;
}

static std::vector<uint32_t> supported_frequencies(const int phy_index,
                                                   bool check_2g) {
  auto channels_to_try =
      check_2g ? openhd::get_channels_2G() : openhd::get_channels_5G();
  const auto tmp = openhd::get_all_channel_frequencies(channels_to_try);
  auto supported_frequencies =
      wifi::commandhelper::iw_get_supported_frequencies(
          phy_index, openhd::get_all_channel_frequencies(channels_to_try));
  return supported_frequencies;
}

static void apply_supported_frequencies(WiFiCard& card) {
  // RTL8812AU - since the openhd driver change, it reliably supports all wifi
  // frequencies, no matter what CRDA has to say
  if (card.devourer_wb_enabled ||
      card.type == WiFiCardType::OPENHD_RTL_88X2AU ||
      card.type == WiFiCardType::OPENHD_RTL_88X2CU ||
      card.type == WiFiCardType::OPENHD_RTL_88X2EU ||
      card.type == WiFiCardType::OPENHD_RTL_8852BU
#ifdef OHD_ENABLE_DEVOURER
      || card.type == WiFiCardType::RTL_88X2AU
#endif
  ) {
    card.supported_frequencies_2G = openhd::get_all_channel_frequencies(
        openhd::get_channels_2G_legal_at_least_one_country());
    card.supported_frequencies_5G = openhd::get_all_channel_frequencies(
        openhd::get_channels_5G_legal_at_least_one_country());
  } else if (card.type == WiFiCardType::OPENHD_RTL_88X2BU
#ifdef OHD_ENABLE_DEVOURER
             || card.type == WiFiCardType::RTL_88X2BU
#endif
  ) {
    card.supported_frequencies_2G = openhd::get_all_channel_frequencies(
        openhd::get_channels_2G_legal_at_least_one_country());
    card.supported_frequencies_5G = openhd::get_all_channel_frequencies(
        openhd::get_channels_5G_legal_at_least_one_country_without_illegal());
  } else {
    // Ask CRDA
    card.supported_frequencies_2G =
        supported_frequencies(card.phy80211_index, true);
    card.supported_frequencies_5G =
        supported_frequencies(card.phy80211_index, false);
  }
}

#ifdef OHD_ENABLE_DEVOURER
namespace {

using UsbLocation = std::pair<int, int>;

bool is_known_8811au_usb_identity(const devourer::UsbDeviceProbe& probe) {
  if (probe.vid != 0x0bda) return false;
  return probe.pid == 0x0811 || probe.pid == 0xa811 || probe.pid == 0xb811;
}

bool devourer_card_enabled(const devourer::UsbDeviceProbe& probe,
                           const char** reason) {
  if (!probe.supported_by_build || probe.chip == devourer::UsbChip::Unknown) {
    if (reason) *reason = "not supported by this Devourer build";
    return false;
  }
  if (probe.chip == devourer::UsbChip::Rtl8812A &&
      is_known_8811au_usb_identity(probe)) {
    if (reason) *reason = "known RTL8811AU 1T1R USB identity";
    return false;
  }
  switch (probe.chip) {
    case devourer::UsbChip::Rtl8821A:
    case devourer::UsbChip::Rtl8821C:
    case devourer::UsbChip::Rtl8733B:
      if (reason) *reason = "1T1R radio";
      return false;
    default:
      if (reason) *reason = "multi-chain Devourer radio";
      return true;
  }
}

std::optional<UsbLocation> usb_location_for_netdev(const std::string& name) {
  std::error_code ec;
  auto path = std::filesystem::canonical(
      std::filesystem::path("/sys/class/net") / name / "device", ec);
  if (ec) return std::nullopt;
  for (int depth = 0; depth < 12 && !path.empty(); ++depth) {
    std::ifstream bus_file(path / "busnum");
    std::ifstream device_file(path / "devnum");
    int bus = 0;
    int device = 0;
    if ((bus_file >> bus) && (device_file >> device)) {
      return UsbLocation{bus, device};
    }
    const auto parent = path.parent_path();
    if (parent == path) break;
    path = parent;
  }
  return std::nullopt;
}

WiFiCardType devourer_card_type(const devourer::UsbDeviceProbe& probe) {
  if (is_known_8811au_usb_identity(probe)) {
    return WiFiCardType::DEVOURER_RTL8811A;
  }
  const auto chip = probe.chip;
  switch (chip) {
    case devourer::UsbChip::Rtl8812A:
      return WiFiCardType::DEVOURER_RTL8812A;
    case devourer::UsbChip::Rtl8821A:
      return WiFiCardType::DEVOURER_RTL8821A;
    case devourer::UsbChip::Rtl8814A:
      return WiFiCardType::DEVOURER_RTL8814A;
    case devourer::UsbChip::Rtl8821C:
      return WiFiCardType::DEVOURER_RTL8821C;
    case devourer::UsbChip::Rtl8822B:
      return WiFiCardType::DEVOURER_RTL8822B;
    case devourer::UsbChip::Rtl8822C:
      return WiFiCardType::DEVOURER_RTL8822C;
    case devourer::UsbChip::Rtl8822E:
      return WiFiCardType::DEVOURER_RTL8822E;
    case devourer::UsbChip::Rtl8733B:
      return WiFiCardType::DEVOURER_RTL8733B;
    case devourer::UsbChip::Rtl8852B:
      return WiFiCardType::DEVOURER_RTL8852B;
    case devourer::UsbChip::Rtl8852C:
      return WiFiCardType::DEVOURER_RTL8852C;
    default:
      return WiFiCardType::UNKNOWN;
  }
}

void apply_devourer_probe(WiFiCard& card,
                          const devourer::UsbDeviceProbe& probe,
                          const bool broadcast_enabled) {
  card.type = devourer_card_type(probe);
  card.chipset_name = probe.chip_name;
  card.devourer_generation = devourer::generation_name(probe.generation);
  card.devourer_chip_id = probe.chip_id;
  card.devourer_wb_enabled = broadcast_enabled;
  apply_supported_frequencies(card);
}

void apply_devourer_usb_detection(std::vector<WiFiCard>& cards) {
  libusb_context* context = nullptr;
  if (libusb_init(&context) != 0) return;
  libusb_device** devices = nullptr;
  const auto count = libusb_get_device_list(context, &devices);
  for (ssize_t i = 0; i < count; ++i) {
    auto* device = devices[i];
    const UsbLocation location{libusb_get_bus_number(device),
                               libusb_get_device_address(device)};
    const auto represented = std::find_if(
        cards.begin(), cards.end(), [&location](const WiFiCard& card) {
          return usb_location_for_netdev(card.device_name) == location;
        });
    const auto probe = devourer::probe_usb_device(
        device, represented != cards.end() && is_realtek_card(*represented));
    if (!probe) continue;
    if (probe->chip == devourer::UsbChip::Unknown) {
      if (represented != cards.end()) {
        represented->type = WiFiCardType::UNKNOWN;
        represented->chipset_name = "unknown";
        represented->devourer_generation = "unknown";
        represented->devourer_chip_id = probe->chip_id;
      }
      openhd::log::get_default()->warn(
          "Devourer could not identify {:04x}:{:04x} at USB {}:{} (chip id "
          "0x{:02x}); keeping it out of wifibroadcast",
          probe->vid, probe->pid, location.first, location.second,
          probe->chip_id);
      continue;
    }
    const char* policy_reason = nullptr;
    if (devourer_card_type(*probe) == WiFiCardType::UNKNOWN ||
        !devourer_card_enabled(*probe, &policy_reason)) {
      if (represented != cards.end()) {
        apply_devourer_probe(*represented, *probe, false);
      }
      openhd::log::get_default()->info(
          "Devourer detected {} at USB {}:{}, but it is not enabled as an "
          "OpenHD broadcast radio ({})",
          probe->chip_name, location.first, location.second,
          policy_reason ? policy_reason : "not compiled or unsupported");
      continue;
    }
    if (represented != cards.end()) {
      apply_devourer_probe(*represented, *probe, true);
      openhd::log::get_default()->info(
          "Devourer identified {} as {} ({}, chip id 0x{:02x})",
          represented->device_name, probe->chip_name,
          devourer::generation_name(probe->generation), probe->chip_id);
      continue;
    }
    WiFiCard card{};
    card.device_name =
        fmt::format("devourer-usb-{}-{}", location.first, location.second);
    card.driver_name = "devourer";
    card.mac = "00:00:00:00:00:00";
    apply_devourer_probe(card, *probe, true);
    cards.push_back(std::move(card));
  }
  if (devices) libusb_free_device_list(devices, 1);
  libusb_exit(context);
}

}  // namespace
#endif

static std::optional<WiFiCard> create_local_artosyn_pseudo_card() {
  std::string iface_name;
  for (int i = 0; i < 16; ++i) {
    const auto dev = fmt::format("/dev/ar_mdev{}", i);
    if (OHDFilesystemUtil::exists(dev)) {
      iface_name = fmt::format("ar_mdev{}", i);
      break;
    }
  }
  if (iface_name.empty() && OHDFilesystemUtil::exists("/dev/artosyn_sdio")) {
    iface_name = "artosyn_sdio";
  }
  if (iface_name.empty()) {
    return std::nullopt;
  }

  WiFiCard card{};
  card.device_name = iface_name;
  card.driver_name = "artosyn";
  card.mac = "00:00:00:00:00:00";
  card.phy80211_index = -1;
  card.type = WiFiCardType::ARTOSYN;
  return card;
}

static void append_local_artosyn_pseudo_if_missing(std::vector<WiFiCard>& cards) {
  const auto pseudo = create_local_artosyn_pseudo_card();
  if (!pseudo.has_value()) {
    return;
  }
  const auto already = std::find_if(
      cards.begin(), cards.end(), [&](const WiFiCard& c) {
        return c.device_name == pseudo->device_name ||
               c.type == WiFiCardType::ARTOSYN;
      });
  if (already == cards.end()) {
    cards.push_back(pseudo.value());
  }
}

// Kernel netdevs may be present before (or even after a failed) USB probe.
// Do not repurpose a Realtek radio as a hotspot when Devourer cannot use it.
static bool is_realtek_card(const WiFiCard& card) {
  const auto driver = OHDUtil::to_uppercase(card.driver_name);
  if (driver.rfind("RTL", 0) == 0 || driver.rfind("RTW", 0) == 0 ||
      driver.find("88XX") != std::string::npos ||
      driver.find("8812") != std::string::npos ||
      driver.find("8822") != std::string::npos ||
      driver.find("8852") != std::string::npos ||
      driver.find("REALTEK") != std::string::npos ||
      card.driver_name == "devourer") return true;
  switch (card.type) {
    case WiFiCardType::OPENHD_RTL_88X2AU:
    case WiFiCardType::OPENHD_RTL_88X2BU:
    case WiFiCardType::OPENHD_RTL_88X2CU:
    case WiFiCardType::OPENHD_RTL_88X2EU:
    case WiFiCardType::OPENHD_RTL_8852BU:
    case WiFiCardType::RTL_88X2AU:
    case WiFiCardType::RTL_88X2BU:
      return true;
    default:
      return !card.devourer_generation.empty();
  }
}

std::optional<WiFiCard> DWifiCards::fill_linux_wifi_card_identifiers(
    const std::string& interface_name) {
  // Determine the correct uevent file for the interface
  std::string filename_device_uevent;
  if (interface_name == "ath0") {
    filename_device_uevent = fmt::format("/sys/class/net/wifi0/device/uevent");
  } else {
    filename_device_uevent =
        fmt::format("/sys/class/net/{}/device/uevent", interface_name);
  }

  // Check if the uevent file exists
  if (!OHDFilesystemUtil::exists(filename_device_uevent)) {
    return std::nullopt;
  }
  const auto device_uevent_content =
      OHDFilesystemUtil::read_file(filename_device_uevent);
  const std::regex driver_regex{"DRIVER=([\\w]+)"};
  std::smatch result;
  if (!std::regex_search(device_uevent_content, result, driver_regex)) {
    openhd::log::get_default()->warn("no result driver regex [{}]",
                                     device_uevent_content);
    return std::nullopt;
  }
  if (result.size() != 2) {
    openhd::log::get_default()->warn("result doesnt match");
    return std::nullopt;
  }
  const std::string driver_name = result[1];

  WiFiCard card{};
  card.device_name = interface_name;
  card.driver_name = driver_name;
  card.type = driver_to_wifi_card_type(driver_name);

  // get the phy index for this card
  const auto filename_phy_index =
      fmt::format("/sys/class/net/{}/phy80211/index", card.device_name);
  const auto phy_val = OHDFilesystemUtil::read_file(filename_phy_index);
  const auto opt_phy_phy80211_index = OHDUtil::string_to_int(phy_val);
  if (!opt_phy_phy80211_index.has_value()) {
    openhd::log::get_default()->warn("Cannot find phy index for card {}",
                                     interface_name);
    return std::nullopt;
  }
  card.phy80211_index = opt_phy_phy80211_index.value();

  // get the mac address for this card
  const auto filename_mac_address =
      fmt::format("/sys/class/net/{}/address", card.device_name);
  auto mac = OHDFilesystemUtil::read_file(filename_mac_address);
  if (mac.empty()) {
    openhd::log::get_default()->warn("Cannot find mac for card {}",
                                     interface_name);
    return std::nullopt;
  }
  OHDUtil::rtrim(mac);
  card.mac = mac;
  if (card.type == WiFiCardType::OPENHD_RTL_88X2AU) {
    const bool custom_hardware =
        OHDFilesystemUtil::exists(std::string(getConfigBasePath()) +
                                  "hardware_vtx_v20.txt") ||
        OHDPlatform::instance().is_x20();
    if (custom_hardware) {
      card.sub_type = WIFI_CARD_SUB_TYPE_RTL8812AU_X20;
    } else {
      card.sub_type = WIFI_CARD_SUB_TYPE_UNKNOWN;
    }
  }
  // Here we are done with the unique identifiers
  assert(!card.device_name.empty());
  assert(!card.mac.empty());
  assert(card.phy80211_index != -1);
  assert(!card.driver_name.empty());
  return card;
}

std::vector<WiFiCard> DWifiCards::discover_connected_wifi_cards() {
  openhd::log::get_default()->trace("WiFi::discover_connected_wifi_cards");
  std::vector<WiFiCard> wifi_cards{};
  static std::atomic_bool refresh_attempted{false};
  const auto config = openhd::load_config();
  if (config.WIFI_MONITOR_CARD_EMULATE) {
    write_wificards_manifest(wifi_cards);
    return wifi_cards;
  }

  auto sysutil_cards_opt = openhd::request_sysutil_wifi_cards();
  if (!sysutil_cards_opt.has_value()) {
    openhd::log::get_default()->warn(
        "WiFi::discover_connected_wifi_cards: sysutils unavailable");
    append_local_artosyn_pseudo_if_missing(wifi_cards);
#ifdef OHD_ENABLE_DEVOURER
    apply_devourer_usb_detection(wifi_cards);
#endif
    write_wificards_manifest(wifi_cards);
    return wifi_cards;
  }

  if (sysutil_cards_opt->empty() &&
      !refresh_attempted.exchange(true)) {
    openhd::log::get_default()->warn(
        "WiFi::discover_connected_wifi_cards: no cards reported, requesting "
        "sysutils refresh");
    if (openhd::request_sysutil_wifi_refresh()) {
      sysutil_cards_opt = openhd::request_sysutil_wifi_cards();
    }
  }
  if (!sysutil_cards_opt.has_value()) {
    openhd::log::get_default()->warn(
        "WiFi::discover_connected_wifi_cards: sysutils unavailable after refresh");
    append_local_artosyn_pseudo_if_missing(wifi_cards);
#ifdef OHD_ENABLE_DEVOURER
    apply_devourer_usb_detection(wifi_cards);
#endif
    write_wificards_manifest(wifi_cards);
    return wifi_cards;
  }

  for (const auto& sys_card : sysutil_cards_opt.value()) {
    if (sys_card.disabled) {
      continue;
    }
    if (sys_card.interface_name.empty()) {
      continue;
    }
    if (sys_card.phy_index < 0) {
      const bool devourer_pseudo_iface =
          sys_card.interface_name.rfind("devourer-usb-", 0) == 0;
      const bool artosyn_pseudo_iface =
          OHDUtil::contains_after_uppercase(sys_card.interface_name,
                                            "AR_MDEV") ||
          OHDUtil::equal_after_uppercase(sys_card.type, "ARTOSYN");
      if (devourer_pseudo_iface) {
        // This is a userspace USB transport, not a kernel netdev. Live libusb
        // discovery below validates and recreates it with the current USB
        // address, so a phy80211 index is neither present nor required.
        openhd::log::get_default()->debug(
            "Ignoring cached Devourer pseudo-interface {}; probing USB live",
            sys_card.interface_name);
      } else if (artosyn_pseudo_iface) {
        WiFiCard card{};
        card.device_name = sys_card.interface_name;
        card.driver_name = sys_card.driver_name;
        card.mac = sys_card.mac.empty() ? "00:00:00:00:00:00" : sys_card.mac;
        card.phy80211_index = -1;
        card.type = WiFiCardType::ARTOSYN;
        wifi_cards.push_back(std::move(card));
        openhd::log::get_default()->debug(
            "Registered pseudo Artosyn interface {} (no phy index)",
            sys_card.interface_name);
      } else {
        openhd::log::get_default()->warn(
            "Skipping WiFi card {} due to missing phy index",
            sys_card.interface_name);
      }
      continue;
    }
    WiFiCard card{};
    // SysUtils caches its inventory. libusb can detach the kernel netdev;
    // only keep kernel entries that still exist and let the live USB probe
    // below recreate detached radios as Devourer pseudo-interfaces.
    if (!OHDFilesystemUtil::exists("/sys/class/net/" + sys_card.interface_name)) {
      continue;
    }
    card.device_name = sys_card.interface_name;
    card.driver_name = sys_card.driver_name;
    card.mac = sys_card.mac;
    card.phy80211_index = sys_card.phy_index;
    if (auto type_opt = wifi_card_type_from_string(sys_card.type)) {
      card.type = type_opt.value();
    } else {
      card.type = driver_to_wifi_card_type(sys_card.driver_name);
    }
    if (card.type == WiFiCardType::OPENHD_RTL_88X2AU) {
      const bool custom_hardware =
          OHDFilesystemUtil::exists(std::string(getConfigBasePath()) +
                                    "hardware_vtx_v20.txt") ||
          OHDPlatform::instance().is_x20();
      card.sub_type = custom_hardware ? WIFI_CARD_SUB_TYPE_RTL8812AU_X20
                                      : WIFI_CARD_SUB_TYPE_UNKNOWN;
    }
    apply_supported_frequencies(card);
    wifi_cards.push_back(std::move(card));
  }
  append_local_artosyn_pseudo_if_missing(wifi_cards);
#ifdef OHD_ENABLE_DEVOURER
  apply_devourer_usb_detection(wifi_cards);
#endif
  openhd::log::get_default()->trace(
      "WiFi::discover_connected_wifi_cards done, n cards: {}",
      wifi_cards.size());
  write_wificards_manifest(wifi_cards);
  return wifi_cards;
}

std::optional<WiFiCard> DWifiCards::process_card(
    const std::string& interface_name) {
  auto card_opt = fill_linux_wifi_card_identifiers(interface_name);
  if (!card_opt.has_value()) {
    return std::nullopt;
  }
  WiFiCard card = card_opt.value();

  // This reported value is right in most cases
  /*const auto supported_freq=
  wifi::commandhelper::iw_get_supported_frequency_bands(card.device_name);
  card.xx_supports_2ghz=supported_freq.supports_any_2G;
  card.xx_supports_5ghz=supported_freq.supports_any_5G;*/
  // but we now also have a method to figure out all the supported channels
  // RTL8812AU - since the openhd driver change, it reliably supports all wifi
  // frequencies, no matter what CRDA has to say
  apply_supported_frequencies(card);
  // Note that this does not necessarily mean this info is right/complete
  // a card might report a specific channel but then since monitor mode is so
  // hack not support the channel in monitor mode
  /*card.supports_monitor_mode =
      wifi::commandhelper::iw_supports_monitor_mode(card.phy80211_index);
  card.is_openhd_supported = is_openhd_supported(card.type);*/
  /*openhd::log::get_default()->debug("Card {} reports driver:{}
     supports_2GHz:{} supports_5GHz:{} supports_monitor_mode:{}
     openhd_supported:{}",
                                    card.device_name,card.driver_name,card.supports_2GHz(),card.supports_5GHz(),
                                    card.supports_monitor_mode,card.is_openhd_supported);*/

  // temporary,hacky, only hotspot on rpi integrated wifi
  /*if (card.type == WiFiCardType::BROADCOM || card.type == WiFiCardType::AIC) {
    card.supports_hotspot = true;
  }*/
  return card;
}

int DWifiCards::n_cards_openhd_wifibroadcast_supported(
    const std::vector<WiFiCard>& cards) {
  int ret = 0;
  for (const auto& card : cards) {
    if (card.supports_openhd_wifibroadcast()) {
      ret++;
    }
  }
  return ret;
}

/// OpenHD optimization: If there are multiple RX card(s), try and show them
// always in the same order, Even if they were detected in a different order
// between boots
std::vector<WiFiCard> reorder_monitor_mode_cards(std::vector<WiFiCard> cards) {
  if (cards.size() <= 1) return cards;
  // If Devourer cards are present, prioritize them first so userspace backend is selected
  std::vector<WiFiCard> devourer_cards;
  for (const auto& card : cards) {
    if (card.devourer_wb_enabled) {
      devourer_cards.push_back(card);
    }
  }
  if (!devourer_cards.empty()) {
    return devourer_cards;
  }
  // card and weather card has been consumed
  std::vector<std::pair<WiFiCard, bool>> tmp;
  for (auto& card : cards) {
    tmp.emplace_back(card, false);
  }
  std::vector<WiFiCard> ret;
  // Optimization 1: always show rtl8812au cards first
  for (auto& card : tmp) {
    if (card.first.type == WiFiCardType::OPENHD_RTL_88X2BU) {
      ret.push_back(card.first);
      card.second = true;
    }
    if (card.first.type == WiFiCardType::OPENHD_RTL_88X2CU) {
      ret.push_back(card.first);
      card.second = true;
    }
    if (card.first.type == WiFiCardType::OPENHD_RTL_88X2EU) {
      ret.push_back(card.first);
      card.second = true;
    }
    if (card.first.type == WiFiCardType::OPENHD_RTL_8852BU) {
      ret.push_back(card.first);
      card.second = true;
    }
  }
  // Append the rest of the card(s)
  for (auto& card : tmp) {
    if (!card.second) {
      // Card is not consumed yet
      ret.push_back(card.first);
    }
  }
  return ret;
}

DWifiCards::ProcessedWifiCards DWifiCards::process_and_evaluate_cards(
    const std::vector<WiFiCard>& discovered_cards, const OHDProfile& profile) {
  // We need to figure out what's the best usage for the card(s) connected to
  // the system based on their capabilities.
  std::vector<WiFiCard> monitor_mode_cards{};
  std::optional<WiFiCard> hotspot_card = std::nullopt;
  const int n_openhd_wifibroadcast_supported_cards =
      n_cards_openhd_wifibroadcast_supported(discovered_cards);
  if (n_openhd_wifibroadcast_supported_cards <= 0) {
    // no monitor mode cards - use any other card(s) for hotspot
    for (const auto& card : discovered_cards) {
      if (card.type == WiFiCardType::ARTOSYN || is_realtek_card(card)) {
        continue;
      }
      hotspot_card = card;
      break;
    }
  } else {
    for (auto& card : discovered_cards) {
      if (card.supports_openhd_wifibroadcast()) {
        monitor_mode_cards.push_back(card);
      } else {
        if (card.type != WiFiCardType::ARTOSYN && !is_realtek_card(card) &&
            hotspot_card == std::nullopt) {
          hotspot_card = card;
        }
      }
    }
  }
  // If Devourer cards are present, prioritize them over legacy kernel netdevs
  std::vector<WiFiCard> devourer_cards;
  std::copy_if(monitor_mode_cards.begin(), monitor_mode_cards.end(),
               std::back_inserter(devourer_cards),
               [](const WiFiCard& card) {
                 return card.devourer_wb_enabled;
               });
  if (!devourer_cards.empty()) {
    if (profile.is_air) {
      if (devourer_cards.size() >= 2) {
        devourer_cards.resize(2);
      } else {
        devourer_cards.resize(1);
      }
    }
    return {devourer_cards, hotspot_card};
  }
  if (profile.is_air && monitor_mode_cards.size() > 1) {
    monitor_mode_cards.resize(1);
  }
  return {reorder_monitor_mode_cards(monitor_mode_cards), hotspot_card};
}

static WiFiCard wait_for_card(const std::string& interface_name) {
  while (true) {
    auto cards = DWifiCards::discover_connected_wifi_cards();
    const auto it = std::find_if(cards.begin(), cards.end(),
                                 [&interface_name](const WiFiCard& card) {
                                   return card.device_name == interface_name;
                                 });
    if (it != cards.end()) {
      return *it;
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    openhd::log::get_default()->debug("Waiting for {}", interface_name);
  }
}

DWifiCards::ProcessedWifiCards DWifiCards::find_cards_from_manual_file(
    const std::vector<std::string>& wifibroadcast_cards,
    const std::string& opt_hotspot_card) {
  ProcessedWifiCards ret{};
  for (const auto& interface : wifibroadcast_cards) {
    auto card = wait_for_card(interface);
    if (card.supports_openhd_wifibroadcast()) {
      ret.monitor_mode_cards.push_back(card);
    } else {
      openhd::log::get_default()->warn(
          "Configured broadcast card {} is not Devourer-enabled; "
          "refusing kernel-driver fallback", interface);
    }
  };
  if (!opt_hotspot_card.empty()) {
    auto card = wait_for_card(opt_hotspot_card);
    if (!is_realtek_card(card)) {
      ret.hotspot_card = card;
    } else {
      openhd::log::get_default()->warn(
          "Configured hotspot card {} is Realtek; refusing kernel-driver use",
          opt_hotspot_card);
    }
  }
  return ret;
}

WiFiCard DWifiCards::create_card_monitor_emulate() {
  WiFiCard ret{};
  ret.type = WiFiCardType::OPENHD_EMULATED;
  ret.driver_name = "dummy";
  ret.supported_frequencies_2G = openhd::get_all_channel_frequencies(
      openhd::get_channels_2G_legal_at_least_one_country());
  ret.supported_frequencies_5G = openhd::get_all_channel_frequencies(
      openhd::get_channels_5G_legal_at_least_one_country());
  return ret;
}

void DWifiCards::recover_zerocd_adapters() {
#ifdef __linux__
  constexpr auto helper = "/usr/local/bin/openhd-zerocd-switch";
  if (OHDFilesystemUtil::exists(helper)) {
    OHDUtil::run_command(helper, {}, false);
  }
#endif
}

static bool realtek_zerocd_present() {
#ifdef __linux__
  std::error_code error;
  for (std::filesystem::directory_iterator device("/sys/bus/usb/devices", error),
       end; !error && device != end; device.increment(error)) {
    std::string vendor, product;
    std::ifstream(device->path() / "idVendor") >> vendor;
    if (vendor != "0bda") continue;
    std::ifstream(device->path() / "idProduct") >> product;
    if (product == "1a2b" || product == "a192") return true;
  }
#endif
  return false;
}

void DWifiCards::main_discover_an_process_wifi_cards(
    const openhd::Config& config, const OHDProfile& m_profile,
    std::shared_ptr<spdlog::logger>& m_console,
    std::vector<WiFiCard>& m_monitor_mode_cards,
    std::optional<WiFiCard>& m_opt_hotspot_card) {
  const auto m_platform = OHDPlatform::instance();
  const std::string blue = "\033[34m";
  const std::string reset = "\033[0m";
  std::cout << blue << "Waiting for wifi card(s)..." << reset << std::endl;
  const bool debug = false;
  if (config.WIFI_MONITOR_CARD_EMULATE) {
    m_monitor_mode_cards.push_back(DWifiCards::create_card_monitor_emulate());
    m_opt_hotspot_card = std::nullopt;
    if (config.WIFI_FORCE_NO_LINK_BUT_HOTSPOT) {
      auto connected_cards = DWifiCards::discover_connected_wifi_cards();
      for (auto& connected_card : connected_cards) {
        if (m_opt_hotspot_card == std::nullopt &&
            !is_realtek_card(connected_card)) {
          m_opt_hotspot_card = connected_card;
        }
      }
    }
    return;
  }
  bool seen_zerocd = config.WIFI_ENABLE_AUTODETECT && realtek_zerocd_present();
  recover_zerocd_adapters();
  if (!config.WIFI_ENABLE_AUTODETECT) {
    // Much easier to do, no weird trying to figure out what to use the card(s)
    // for Much easier to do, no weird trying to figure out what to use the
    // card(s) for
    auto processed = DWifiCards::find_cards_from_manual_file(
        config.WIFI_WB_LINK_CARDS, config.WIFI_WIFI_HOTSPOT_CARD);
    m_monitor_mode_cards = processed.monitor_mode_cards;
    m_opt_hotspot_card = processed.hotspot_card;
    if (m_profile.is_air && m_monitor_mode_cards.size() > 1) {
      const bool two_devourer_cards =
          m_monitor_mode_cards[0].devourer_wb_enabled &&
          m_monitor_mode_cards[1].devourer_wb_enabled;
      if (two_devourer_cards) {
        m_console->info(
            "Keeping two Devourer Air radios for adaptive channel scouting");
        m_monitor_mode_cards.resize(2);
      } else {
        m_console->warn("WB only supports one non-Devourer wifi card on air");
        m_monitor_mode_cards.resize(1);
      }
    }
    return;
  }
  // We need to discover the connected cards and reason about their usage
  // Find out which cards are connected first
  auto connected_cards = DWifiCards::discover_connected_wifi_cards();
  const bool devourer_card_ready = std::any_of(
      connected_cards.begin(), connected_cards.end(),
      [](const WiFiCard& card) { return card.devourer_wb_enabled; });
  // Issue on rpi with Atheros: For some reason, openhd is sometimes started
  // before the card finishes some initialization steps ?! and is therefore not
  // discovered. Change January 05, 23: We always wait for a card doing monitor
  // mode unless a (developer) has specified the option to do otherwise (which
  // can be usefully for testing, but is not a behaviour we want when running on
  // a user image)
  const auto begin = std::chrono::steady_clock::now();
  while (!devourer_card_ready) {
    const auto n_openhd_supported_cards =
        DWifiCards::n_cards_openhd_wifibroadcast_supported(connected_cards);
    // On the air unit, we stop the discovery as soon as we have one wb capable
    // card
    if (m_profile.is_air && n_openhd_supported_cards >= 1) {
      break;
    }
    // On the ground unit, we stop the discovery as soon as we have 2 or more wb
    // capable card(s), or timeout
    if (m_profile.is_ground() && n_openhd_supported_cards >= 2) {
      break;
    }
    seen_zerocd = seen_zerocd || realtek_zerocd_present();
    // Keep polling through USB re-enumeration even while the old device is
    // absent. SysUtils allows udev to try first, then runs bounded retries.
    const auto timeout = seen_zerocd && n_openhd_supported_cards == 0
                             ? std::chrono::seconds(100)
                             : std::chrono::seconds(10);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    if (debug) {
      const auto message = fmt::format("Waiting for supported WiFi, Found:{}",
                                       n_openhd_supported_cards);
      if (elapsed > std::chrono::seconds(3)) {
        m_console->warn(message);
      } else {
        m_console->debug(message);
      }
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    recover_zerocd_adapters();
    connected_cards = DWifiCards::discover_connected_wifi_cards();
    if (elapsed > timeout) {
      if (DWifiCards::n_cards_openhd_wifibroadcast_supported(connected_cards) <=
          0) {
        m_console->warn("No openhd wifibroadcast card found");
        m_console->warn("Link not functional");
      }
      break;
    }
  }
  // now decide what to use the card(s) for
  const auto evaluated =
      DWifiCards::process_and_evaluate_cards(connected_cards, m_profile);
  m_monitor_mode_cards = evaluated.monitor_mode_cards;
  m_opt_hotspot_card = evaluated.hotspot_card;
}
