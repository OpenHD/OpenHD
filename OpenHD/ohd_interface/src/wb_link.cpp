#include "openhd_link_usage.hpp"
#include "channel_survey_average.h"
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

#include "wb_link.h"
#include "devourer_log.h"
#include "openhd_video_feedback.h"

#include "wifi_command_helper.h"
// #include "wifi_command_helper2.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string_view>
#include <optional>
#include <sodium.h>
#include <unordered_map>
#include <utility>

#include "config_paths.h"
#include "openhd_bitrate.h"
#include "openhd_config.h"
#include "openhd_global_constants.hpp"
#include "openhd_platform.h"
#include "openhd_secondary_telemetry.hpp"
#include "openhd_reboot_util.h"
#include "openhd_sock.h"
#include "openhd_spdlog.h"
#include "openhd_thermal.h"
#include "openhd_util.h"
#include "openhd_util_filesystem.h"
#include "wb_link_helper.h"
#include "wb_video_latency.h"
#include "../lib/wifibroadcast/wifibroadcast/src/fec/FECConstants.hpp"
#include "wb_link_rate_helper.hpp"
#include "wifi_card.h"
#include "wifi_card_recovery.h"
#include "nexmon_scout.h"
#include "esp_analyse.h"

static constexpr auto WB_LINK_ARM_CHANGED_TX_POWER_TAG = "wb_link_tx_power";
int complainOnce = 0;
static constexpr int WB_RETRANSMISSION_HISTORY_MIN_MS = 1;
static constexpr int WB_RETRANSMISSION_HISTORY_MAX_MS = 100;
static constexpr size_t WB_RETRANSMISSION_HISTORY_MIN_SIZE = 10;
static constexpr size_t WB_RETRANSMISSION_HISTORY_MAX_SIZE = 20000;

namespace {

constexpr int OTA_BRIDGE_PORT = 47600;
constexpr int OTA_CLIENT_PORT = 47601;
constexpr int OTA_GROUND_TX_RADIO_PORT = 24;
constexpr int OTA_AIR_TX_RADIO_PORT = 25;
constexpr std::size_t OTA_MAX_DATAGRAM = 937;

std::optional<int> read_proc_int(const std::string& base_dir,
                                 const std::string& entry) {
  return OHDFilesystemUtil::read_int_from_file(base_dir + "/" + entry);
}

std::vector<std::string> build_proc_device_candidates(
    const std::string& device_name) {
  std::vector<std::string> names;
  if (device_name.empty()) {
    return names;
  }
  names.push_back(device_name);
  static constexpr const char* kMonSuffix = "mon";
  const auto suffix_len = std::strlen(kMonSuffix);
  if (device_name.size() > suffix_len &&
      device_name.rfind(kMonSuffix) == device_name.size() - suffix_len) {
    names.push_back(device_name.substr(0, device_name.size() - suffix_len));
  } else {
    names.push_back(device_name + kMonSuffix);
  }
  return names;
}

std::optional<std::string> find_proc_base_for_device(
    const std::string& device_name) {
  static std::unordered_map<std::string, std::string> cache;
  auto it = cache.find(device_name);
  if (it != cache.end()) {
    if (it->second.empty()) return std::nullopt;
    return it->second;
  }

  const std::string proc_net = "/proc/net";
  if (!OHDFilesystemUtil::exists(proc_net)) {
    cache[device_name] = "";
    return std::nullopt;
  }

  const auto device_candidates = build_proc_device_candidates(device_name);
  const auto driver_dirs =
      OHDFilesystemUtil::getAllEntriesFilenameOnlyInDirectory(proc_net);
  for (const auto& driver_dir : driver_dirs) {
    for (const auto& dev_name : device_candidates) {
      const std::string candidate = proc_net + "/" + driver_dir + "/" + dev_name;
      if (OHDFilesystemUtil::exists(candidate + "/thermal_state")) {
        cache[device_name] = candidate;
        return candidate;
      }
    }
  }

  cache[device_name] = "";
  return std::nullopt;
}

std::optional<std::string> resolve_proc_base_dir(
    const std::string& driver_name, const std::string& device_name) {
  const auto device_candidates = build_proc_device_candidates(device_name);
  for (const auto& dev_name : device_candidates) {
    const std::string proc_base = "/proc/net/" + driver_name + "/" + dev_name;
    if (OHDFilesystemUtil::exists(proc_base)) {
      return proc_base;
    }
  }
  return find_proc_base_for_device(device_name);
}

int extract_temperature_from_thermal_state(const std::string& input) {
  auto pos = input.find("temperature:");
  if (pos == std::string::npos) return 0;
  pos += std::string("temperature:").length();
  while (pos < input.size() &&
         std::isspace(static_cast<unsigned char>(input[pos])))
    ++pos;
  bool neg = (pos < input.size() && input[pos] == '-');
  if (neg) ++pos;
  auto end = pos;
  while (end < input.size() &&
         std::isdigit(static_cast<unsigned char>(input[end])))
    ++end;
  if (end == pos) return 0;
  int v = std::stoi(input.substr(pos, end - pos));
  return neg ? -v : v;
}

std::optional<int> read_proc_temperature(const std::string& base_dir) {
  const auto content =
      OHDFilesystemUtil::opt_read_file(base_dir + "/thermal_state", false);
  if (!content.has_value()) return std::nullopt;
  const int temp = extract_temperature_from_thermal_state(content.value());
  if (temp == 0) return std::nullopt;
  return temp;
}

struct SysutilPowerProfile {
  int lowest = 0;
  int low = 0;
  int mid = 0;
  int high = 0;
  std::string mode;
};

constexpr const char* kDefaultBindPhrase = "O-p-e-n-H-D";
static constexpr std::array<uint8_t, crypto_pwhash_SALTBYTES> kSaltAir{
    41, 129, 7, 201, 56, 11, 77, 90, 223, 5, 19, 41, 88, 93, 100, 11};
static constexpr std::array<uint8_t, crypto_pwhash_SALTBYTES> kSaltGnd{
    92, 18, 66, 220, 171, 9, 14, 207, 12, 44, 97, 2, 51, 99, 17, 221};

std::optional<wb::KeyPairTxRx> derive_default_wb_keypair() {
  if (sodium_init() == -1) {
    return std::nullopt;
  }

  std::array<uint8_t, crypto_box_SEEDBYTES> seed_air{};
  std::array<uint8_t, crypto_box_SEEDBYTES> seed_gnd{};

  if (crypto_pwhash(seed_air.data(), seed_air.size(), kDefaultBindPhrase,
                    std::strlen(kDefaultBindPhrase), kSaltAir.data(),
                    crypto_pwhash_OPSLIMIT_INTERACTIVE,
                    crypto_pwhash_MEMLIMIT_INTERACTIVE,
                    crypto_pwhash_ALG_DEFAULT) != 0) {
    return std::nullopt;
  }
  if (crypto_pwhash(seed_gnd.data(), seed_gnd.size(), kDefaultBindPhrase,
                    std::strlen(kDefaultBindPhrase), kSaltGnd.data(),
                    crypto_pwhash_OPSLIMIT_INTERACTIVE,
                    crypto_pwhash_MEMLIMIT_INTERACTIVE,
                    crypto_pwhash_ALG_DEFAULT) != 0) {
    return std::nullopt;
  }

  wb::KeyPairTxRx keypair{};
  crypto_box_seed_keypair(keypair.key_1.public_key.data(),
                          keypair.key_1.secret_key.data(), seed_air.data());
  crypto_box_seed_keypair(keypair.key_2.public_key.data(),
                          keypair.key_2.secret_key.data(), seed_gnd.data());
  return keypair;
}

int parse_power_value(const std::string& value) {
  std::string trimmed = value;
  OHDUtil::trim(trimmed);
  if (trimmed.empty()) {
    return 0;
  }
  const auto parsed = OHDUtil::string_to_int(trimmed);
  if (!parsed.has_value()) {
    return 0;
  }
  return parsed.value();
}

std::optional<SysutilPowerProfile> to_power_profile(
    const openhd::SysutilWifiCardInfo& card) {
  const int lowest = parse_power_value(card.power_lowest);
  const int low = parse_power_value(card.power_low);
  const int mid = parse_power_value(card.power_mid);
  const int high = parse_power_value(card.power_high);
  const int min_value = parse_power_value(card.power_min);
  const int max_value = parse_power_value(card.power_max);
  const bool has_values =
      lowest > 0 || low > 0 || mid > 0 || high > 0 || min_value > 0 ||
      max_value > 0;
  if (!has_values) {
    return std::nullopt;
  }
  SysutilPowerProfile profile{};
  profile.lowest = lowest > 0 ? lowest : min_value;
  profile.low = low;
  profile.mid = mid;
  profile.high = high > 0 ? high : max_value;
  if (profile.low <= 0) {
    profile.low = profile.lowest;
  }
  if (profile.mid <= 0) {
    if (min_value > 0 && max_value > 0) {
      profile.mid = (min_value + max_value) / 2;
    } else if (profile.low > 0) {
      profile.mid = profile.low;
    } else if (profile.high > 0) {
      profile.mid = profile.high;
    }
  }
  if (profile.high <= 0) {
    profile.high = profile.mid;
  }
  if (profile.lowest <= 0) {
    profile.lowest = profile.low > 0 ? profile.low : profile.mid;
  }
  profile.mode = OHDUtil::to_uppercase(card.power_mode);
  return profile;
}

std::unordered_map<std::string, SysutilPowerProfile>
load_sysutil_power_profiles() {
  std::unordered_map<std::string, SysutilPowerProfile> profiles;
  auto cards_opt = openhd::request_sysutil_wifi_cards();
  if (!cards_opt.has_value()) {
    return profiles;
  }
  for (const auto& card : cards_opt.value()) {
    if (card.interface_name.empty()) {
      continue;
    }
    auto profile_opt = to_power_profile(card);
    if (!profile_opt.has_value()) {
      continue;
    }
    profiles.emplace(card.interface_name, profile_opt.value());
  }
  return profiles;
}

int power_level_to_value(const SysutilPowerProfile& profile, int level) {
  // Non-Devourer profiles keep their calibrated ceiling at 100%. Intermediate
  // slider positions interpolate in native index space or logarithmic mW
  // space; 0..20 intentionally share the profile's safe lowest target.
  if (level <= 20) return profile.lowest;
  if (level >= 100) return profile.high;
  int from_level = 20, to_level = 40;
  int from_value = profile.lowest, to_value = profile.low;
  if (level > 40 && level <= 80) {
    from_level = 40;
    to_level = 80;
    from_value = profile.low;
    to_value = profile.mid;
  } else if (level > 80) {
    from_level = 80;
    to_level = 100;
    from_value = profile.mid;
    to_value = profile.high;
  }
  const double fraction = static_cast<double>(level - from_level) /
                          static_cast<double>(to_level - from_level);
  if (profile.mode == "MW" && from_value > 0 && to_value > 0) {
    return static_cast<int>(std::lround(std::exp(
        std::log(static_cast<double>(from_value)) * (1.0 - fraction) +
        std::log(static_cast<double>(to_value)) * fraction)));
  }
  return static_cast<int>(std::lround(
      from_value + (to_value - from_value) * fraction));
}

using openhd::is_valid_power_level;
using openhd::devourer_power_offset_qdb;

static_assert(devourer_power_offset_qdb(0) == -127);
static_assert(devourer_power_offset_qdb(openhd::WB_TX_POWER_LEVEL_20) == -64);
static_assert(devourer_power_offset_qdb(openhd::WB_TX_POWER_LEVEL_40) == -40);
static_assert(devourer_power_offset_qdb(openhd::WB_TX_POWER_LEVEL_60) == -24);
static_assert(devourer_power_offset_qdb(openhd::WB_TX_POWER_LEVEL_80) == -12);
static_assert(devourer_power_offset_qdb(openhd::WB_TX_POWER_LEVEL_100) == 0);
static_assert(devourer_power_offset_qdb(150) == 0);

bool is_valid_power_value(int value, bool use_index) {
  if (use_index) {
    return value >= 0;
  }
  return openhd::is_valid_tx_power_milli_watt(value);
}

bool card_uses_tx_power_index(const WiFiCard& card) {
  return card.devourer_wb_enabled ||
         card.type == WiFiCardType::OPENHD_RTL_88X2AU;
}

constexpr uint32_t DEVOURER_META_ACTIVE_MASK_SHIFT = 8;
constexpr uint32_t DEVOURER_META_ACTIVE_COUNT_SHIFT = 12;
constexpr uint32_t DEVOURER_META_VERDICT_SHIFT = 16;
constexpr uint32_t DEVOURER_META_QUALITY_VALID = 1u << 19;
constexpr uint32_t DEVOURER_META_PATHS_VALID = 1u << 20;
constexpr uint32_t DEVOURER_META_THERMAL_VALID = 1u << 21;
constexpr uint32_t DEVOURER_META_NOISE_VALID = 1u << 22;
constexpr uint32_t DEVOURER_META_EVM_VALID = 1u << 23;
constexpr uint32_t DEVOURER_META_ABS_NOISE = 1u << 24;

int8_t clamp_i8(const double value) {
  return static_cast<int8_t>(std::clamp<int>(
      static_cast<int>(std::lround(value)), -128, 127));
}

std::string resolve_power_mode(const SysutilPowerProfile& profile,
                               const WiFiCard& card) {
  if (!profile.mode.empty()) {
    return profile.mode;
  }
  return card_uses_tx_power_index(card) ? "INDEX" : "MW";
}

}  // namespace

WBLink::WBLink(OHDProfile profile, std::vector<WiFiCard> broadcast_cards)
    : m_profile(std::move(profile)),
      m_broadcast_cards(std::move(broadcast_cards)),
      m_recommended_max_fec_blk_size_for_this_platform(
          get_fec_max_block_size_for_platform()) {
  m_console = openhd::log::create_or_get("wb_streams");
  assert(m_console);
  m_frame_drop_helper.set_console(m_console);
  m_console->info("Broadcast cards:{}", debug_cards(m_broadcast_cards));
  // sanity checks
  if (m_broadcast_cards.empty()) {
    // NOTE: Here we crash, since it would be a programmer(s) error
    // Air needs exactly one wifi card
    // ground supports rx diversity, therefore can have more than one card
    m_console->error(
        "Without at least one wifi card, the stream(s) cannot be started");
    exit(1);
  }
  // this fetches the last settings, otherwise creates default ones
  m_settings = std::make_unique<openhd::WBLinkSettingsHolder>(
      m_profile, m_broadcast_cards);
  if (m_profile.is_air) {
    auto& actions = openhd::LinkActionHandler::instance();
    actions.wb_legacy_auto_bitrate = [this] { return bool(m_settings->get_settings().enable_wb_video_variable_bitrate); };
    actions.wb_sync_auto_bitrate = [this](bool enabled) {
      if (bool(m_settings->get_settings().enable_wb_video_variable_bitrate) == enabled) return;
      m_settings->unsafe_get_settings().enable_wb_video_variable_bitrate = enabled;
      m_settings->persist();
    };
  }
  if (m_profile.is_ground()) {
    int init_width =
        static_cast<int>(m_settings->get_settings().wb_gnd_rx_channel_width);
    if (!(init_width == 10 || init_width == 20 || init_width == 40)) {
      init_width = openhd::DEFAULT_GND_RX_CHANNEL_WIDTH;
    }
    m_gnd_curr_rx_channel_width = init_width;
  }
  WBTxRx::Options txrx_options{};
  txrx_options.session_key_packet_interval = SESSION_KEY_PACKETS_INTERVAL;
  txrx_options.use_gnd_identifier = m_profile.is_ground();
  txrx_options.debug_rssi = 0;
  txrx_options.debug_multi_rx_packets_variance = false;
  txrx_options.tx_without_pcap = true;
  txrx_options.set_tx_sock_qdisc_bypass = true;
  txrx_options.enable_auto_switch_tx_card = false;  // TODO remove me
  txrx_options.max_sane_injection_time = std::chrono::milliseconds(1);
  txrx_options.rx_radiotap_debug_level =
      openhd::load_config().GEN_RF_METRICS_LEVEL;
  // txrx_options.advanced_debugging_rx= true;
  // txrx_options.debug_decrypt_time= true;
  // txrx_options.debug_encrypt_time= true;
  // txrx_options.debug_packet_gaps= true;
  txrx_options.secure_keypair = std::nullopt;
  auto default_keypair = derive_default_wb_keypair();
  m_scout_keypair = default_keypair;
  if (default_keypair.has_value()) {
    txrx_options.secure_keypair = default_keypair;
    std::copy_n(default_keypair->key_1.secret_key.begin(),
                m_devourer_fhss_key.size(), m_devourer_fhss_key.begin());
    m_console->info("Using built-in default keypair.");
  } else {
    m_console->error("Failed to derive built-in default keypair.");
  }
  // txrx_options.log_all_received_packets= true;
  // txrx_options.log_all_received_validated_packets= true;
  // txrx_options.advanced_latency_debugging_rx=true;
  // const auto card_names = openhd::wb::get_card_names(m_broadcast_cards);
  // assert(!card_names.empty());
  std::vector<wifibroadcast::WifiCard> tmp_wifi_cards;
  for (const auto& card : m_broadcast_cards) {
    if (card.type == WiFiCardType::OPENHD_EMULATED) {
      assert(m_broadcast_cards.size() == 1);
      tmp_wifi_cards.push_back(
          wifibroadcast::create_card_emulate(m_profile.is_air));
    } else {
      int wb_type = card.type == WiFiCardType::OPENHD_RTL_88X2AU ? 1 : 0;
      tmp_wifi_cards.push_back(
          wifibroadcast::WifiCard{card.device_name, wb_type});
    }
  }
  // The single-core Pico must leave CPU time for USB, camera and networking.
  txrx_options.receive_thread_max_realtime =
      !OHDPlatform::instance().is_luckfox_pico();
  txrx_options.use_devourer =
      openhd::wb::use_devourer_backend(m_broadcast_cards);
  if (txrx_options.use_devourer) {
    // RV1106's host can lose a ZeroCD-switched Jaguar radio on USB reset.
    // Devourer still claims it exclusively and runs its chip power sequence.
    txrx_options.devourer_reset_usb_on_open =
        !OHDPlatform::instance().is_luckfox_pico();
    txrx_options.devourer_register_batching =
        !OHDPlatform::instance().is_luckfox_pico();
    const auto settings = m_settings->snapshot();
    txrx_options.devourer_frequency_mhz = settings.wb_frequency;
    if (settings.wb_enable_devourer_logging ||
        openhd::log::persistent_logging_enabled()) {
      const auto directory = openhd::log::persistent_log_directory();
      txrx_options.devourer_log_path = openhd::log::prepare_devourer_log(directory);
    }
    txrx_options.devourer_channel_width_mhz =
        m_profile.is_air
            ? static_cast<int>(settings.wb_air_tx_channel_width)
            : m_gnd_curr_rx_channel_width.load();
    m_console->info("Selected OpenIPC Devourer userspace WiFi backend");
  }
  m_tx_header_1 = std::make_shared<RadiotapHeaderTxHolder>(m_profile.is_air);
  m_tx_header_2 = std::make_shared<RadiotapHeaderTxHolder>(m_profile.is_air);
  {
    const auto settings = m_settings->snapshot();
    auto mcs_index = m_profile.is_air
                         ? static_cast<int>(settings.wb_air_mcs_index)
                         : static_cast<int>(settings.wb_gnd_uplink_mcs_index);
    int tx_channel_width = static_cast<int>(settings.wb_air_tx_channel_width);
    if (m_profile.is_ground()) {
      // Devourer uplink follows the tuned baseband width.
      tx_channel_width = txrx_options.use_devourer
                             ? m_gnd_curr_rx_channel_width.load()
                             : 20;
    }
    // const bool set_flag_tx_no_ack = m_profile.is_ground() ? false :
    // !settings.wb_tx_use_ack;
    //  On ground, we default to a high retransmit count.
    //  On air, we default to no retransmit, unless explicitly enabled
    bool tx_set_high_retransmit_count = true;
    if (m_profile.is_air) {
      if (m_settings->get_settings().wb_dev_air_set_high_retransmit_count) {
        tx_set_high_retransmit_count = true;
      } else {
        tx_set_high_retransmit_count = false;
      }
    }
    const bool set_flag_tx_no_ack = !tx_set_high_retransmit_count;
    auto tmp_params =
        RadiotapHeaderTx::UserSelectableParams{tx_channel_width,
                                               settings.wb_enable_short_guard,
                                               settings.wb_enable_stbc,
                                               settings.wb_enable_ldpc,
                                               mcs_index,
                                               set_flag_tx_no_ack};
    m_console->debug("{}", RadiotapHeaderTx::user_params_to_string(tmp_params));
    m_tx_header_1->thread_safe_set(tmp_params);
    // Devourer management and session keys need to survive weak links and
    // announce the next width even when the video PHY settings are aggressive.
    const auto tmp_params2 = txrx_options.use_devourer
        ? RadiotapHeaderTx::UserSelectableParams{20, false, 0, false, 0, true}
        : RadiotapHeaderTx::UserSelectableParams{20,
                                               settings.wb_enable_short_guard,
                                               settings.wb_enable_stbc,
                                               settings.wb_enable_ldpc,
                                               mcs_index,
                                               true};
    m_tx_header_2->thread_safe_set(tmp_params2);
  }
  if (!m_profile.is_air) {
    txrx_options.external_crypto_video_streams = {
        openhd::VIDEO_PRIMARY_RADIO_PORT, openhd::VIDEO_SECONDARY_RADIO_PORT};
  }
  m_wb_txrx =
      std::make_shared<WBTxRx>(tmp_wifi_cards, txrx_options, m_tx_header_2);
  m_video_crypto_available = m_wb_txrx->load_external_encryption_plugin();
  m_wb_txrx->m_fatal_error_cb = [this](int error) {
    on_wifi_card_fatal_error();
  };
  auto& runtime_settings = m_settings->unsafe_get_settings();
  if (runtime_settings.wb_enable_adaptive_channel &&
      txrx_options.use_devourer && m_broadcast_cards.size() >= 2) {
    runtime_settings.wb_enable_redundant_tx = false;
    m_settings->persist();
  }
  if (runtime_settings.wb_enable_fhss) {
    runtime_settings.wb_enable_adaptive_channel = false;
    runtime_settings.wb_enable_redundant_tx = false;
    m_settings->persist();
  }
  m_wb_txrx->set_enable_redundant_tx(
      runtime_settings.wb_enable_redundant_tx);
  auto dummy = m_wb_txrx->get_dummy_link();
  if (dummy) {
    dummy->set_drop_mode(DIRTY_emulate_drop_mode);
  }
  {
    // Setup the tx & rx instances for telemetry. Telemetry is bidirectional,aka
    // tx radio port on air is the same as rx on ground and verse visa
    const auto settings = m_settings->unsafe_get_settings();
    const bool enable_retransmission_telemetry =
        settings.wb_enable_retransmission_telemetry ||
        settings.wb_enable_retransmission;
    const bool enable_retransmission_rc =
        settings.wb_enable_retransmission_rc ||
        settings.wb_enable_retransmission;
    uint8_t retransmission_mask = 0;
    if (enable_retransmission_telemetry) {
      retransmission_mask |= (1u << WB_PACKET_TYPE_TELEMETRY);
    }
    if (enable_retransmission_rc) {
      retransmission_mask |= (1u << WB_PACKET_TYPE_RC);
    }
    const auto radio_port_rx =
        m_profile.is_air ? openhd::TELEMETRY_WIFIBROADCAST_RX_RADIO_PORT
                         : openhd::TELEMETRY_WIFIBROADCAST_TX_RADIO_PORT;
    const auto radio_port_tx =
        m_profile.is_air ? openhd::TELEMETRY_WIFIBROADCAST_TX_RADIO_PORT
                         : openhd::TELEMETRY_WIFIBROADCAST_RX_RADIO_PORT;
    auto cb_rx = [this](const uint8_t* data, int data_len) {
      m_last_received_packet_ts_ms = openhd::util::steady_clock_time_epoch_ms();
      auto shared =
          std::make_shared<std::vector<uint8_t>>(data, data + data_len);
      on_receive_telemetry_data(shared);
    };
    WBStreamRx::Options options_tele_rx{};
    options_tele_rx.enable_fec = false;
    options_tele_rx.radio_port = radio_port_rx;
    options_tele_rx.enable_threading = true;
    options_tele_rx.enable_retransmission = retransmission_mask != 0;
    options_tele_rx.retransmission_packet_type_mask = retransmission_mask;
    options_tele_rx.retransmission_request_retries =
        settings.wb_retransmission_request_retries;
    // receive queue: On air, up to 16 packets
    // On ground, up to 32 packets
    options_tele_rx.packet_queue_size = m_profile.is_air ? 16 : 32;
    m_wb_tele_rx = std::make_unique<WBStreamRx>(m_wb_txrx, options_tele_rx);
    m_wb_tele_rx->set_callback(cb_rx);
    WBStreamTx::Options options_tele_tx{};
    options_tele_tx.dequeue_thread_max_realtime =
        !OHDPlatform::instance().is_luckfox_pico();
    options_tele_tx.enable_fec = false;
    options_tele_tx.radio_port = radio_port_tx;
    options_tele_tx.default_packet_type = WB_PACKET_TYPE_TELEMETRY;
    options_tele_tx.enable_retransmission = retransmission_mask != 0;
    options_tele_tx.retransmission_packet_type_mask = retransmission_mask;
    // Transmission queue: On air, up to 32 packets
    // On ground, up to 16 packets
    options_tele_tx.packet_data_queue_size = m_profile.is_air ? 32 : 16;
    m_wb_tele_tx =
        std::make_unique<WBStreamTx>(m_wb_txrx, options_tele_tx, m_tx_header_1);
    m_wb_tele_tx->set_encryption(true);
  }
  {
    // Video is unidirectional, aka always goes from air pi to ground pi
    if (m_profile.is_air) {
      // we transmit video
      WBStreamTx::Options options_video_tx{};
      options_video_tx.dequeue_thread_max_realtime =
          !OHDPlatform::instance().is_luckfox_pico();
      options_video_tx.enable_fec = true;
      // Enable retransmission if configured
      const auto settings = m_settings->unsafe_get_settings();
      const bool enable_retransmission_video =
          settings.wb_enable_retransmission_video ||
          settings.wb_enable_retransmission;
      options_video_tx.enable_retransmission = enable_retransmission_video;
      options_video_tx.retransmission_packet_type_mask =
          (1u << WB_PACKET_TYPE_VIDEO);
      options_video_tx.default_packet_type = WB_PACKET_TYPE_VIDEO;

      // For now, have a fifo of X frame(s) to smooth out extreme edge cases of
      // bitrate overshoot
      // TODO: In ohd_video,  differentiate between "frame" and NALU (nalu can
      // also be config data) such that we can make this queue smaller.
      options_video_tx.block_data_queue_size = 2;
      options_video_tx.allow_video_repair = true;
      options_video_tx.radio_port = openhd::VIDEO_PRIMARY_RADIO_PORT;
      auto primary = std::make_unique<WBStreamTx>(m_wb_txrx, options_video_tx,
                                                  m_tx_header_1);
      options_video_tx.allow_video_repair = false;
      options_video_tx.radio_port = openhd::VIDEO_SECONDARY_RADIO_PORT;
      auto secondary = std::make_unique<WBStreamTx>(m_wb_txrx, options_video_tx,
                                                    m_tx_header_1);
      primary->set_encryption(false);
      secondary->set_encryption(false);
      openhd::VideoFeedbackPort::air().bind(
          [tx = primary.get()](const openhd::VideoFeedback& v) {
            video_repair::Report report;
            auto& msg = report.feedback;
            msg.header.stream_packet_idx = v.sequence;
            if (v.first < 128) msg.request(v.first);
            if (v.second < 128) msg.request(v.second);
            if (v.flags & 1) {
              msg.header.packet_type = video_repair::kReport;
              msg.header.total_length = sizeof(report);
              msg.header.packet_flags = (v.flags >> 1) & 1;
              report.expected = v.expected;
              report.missing = v.missing;
            }
            tx->on_uart_feedback(report);
            return true;
          });
      m_wb_video_tx_list.push_back(std::move(primary));
      m_wb_video_tx_list.push_back(std::move(secondary));
      m_subframe_tx_queues.resize(m_wb_video_tx_list.size());
      WBStreamTx::Options options_audio_tx{};
      options_audio_tx.dequeue_thread_max_realtime =
          !OHDPlatform::instance().is_luckfox_pico();
      options_audio_tx.enable_fec = false;
      options_audio_tx.radio_port = openhd::AUDIO_WIFIBROADCAST_PORT;
      options_audio_tx.packet_data_queue_size = 16;
      options_audio_tx.default_packet_type = WB_PACKET_TYPE_TELEMETRY;
      m_wb_audio_tx = std::make_unique<WBStreamTx>(m_wb_txrx, options_audio_tx,
                                                   m_tx_header_1);
    } else {
      // we receive video
      auto receive_video = [this](int stream, const uint8_t* data, int length) {
        namespace timing = openhd::wb_latency;
        if (length > 0) {
          if (const auto stamp = timing::read_stamp(data, length)) {
            timing::ReceiverTiming::instance().picture_end(
                stream, stamp->air_us, timing::monotonic_us());
            // Keep the forwarded RTP bytes identical for display and recorders.
            std::vector<uint8_t> original;
            original.reserve(length - timing::timing_size);
            original.insert(original.end(), data, data + stamp->header_size);
            original[0] &= ~0x10;
            original.insert(original.end(),
                            data + stamp->header_size + timing::timing_size,
                            data + length);
            on_receive_video_data(stream, original.data(), original.size());
            return;
          }
        }
        on_receive_video_data(stream, data, length);
      };
      auto cb1 = [receive_video](const uint8_t* data, int length) {
        receive_video(0, data, length);
      };
      auto cb2 = [receive_video](const uint8_t* data, int length) {
        receive_video(1, data, length);
      };
      auto cb_audio = [this](const uint8_t* data, int data_len) {
        on_receive_audio_data(data, data_len);
      };
      WBStreamRx::Options options_video_rx{};
      // options_video_rx.enable_fec_debug_log=true;
      options_video_rx.enable_fec = true;
      options_video_rx.radio_port = openhd::VIDEO_PRIMARY_RADIO_PORT;
      options_video_rx.forward_gapped_fragments =
          DIRTY_forward_gapped_fragments;
      const auto settings = m_settings->unsafe_get_settings();
      const bool enable_retransmission_video =
          settings.wb_enable_retransmission_video ||
          settings.wb_enable_retransmission;
      options_video_rx.enable_retransmission = enable_retransmission_video;
      options_video_rx.retransmission_packet_type_mask =
          (1u << WB_PACKET_TYPE_VIDEO);
      options_video_rx.retransmission_request_retries =
          settings.wb_retransmission_request_retries;
      options_video_rx.repair_header = m_tx_header_2;
      options_video_rx.send_uart_feedback = [](const video_repair::Report& report) {
        openhd::VideoFeedback v;
        const auto& msg = report.feedback;
        v.sequence = msg.header.stream_packet_idx;
        for (unsigned j = 0; j < 128; ++j) {
          if (!msg.wants(j)) continue;
          if (v.first == 255) v.first = j;
          else { v.second = j; break; }
        }
        if (msg.header.packet_type == video_repair::kReport) {
          v.flags = 1 | (msg.header.packet_flags << 1);
          v.expected = std::min<uint32_t>(65535, report.expected);
          v.missing = std::min<uint32_t>(65535, report.missing);
        }
        return openhd::VideoFeedbackPort::ground().deliver(v);
      };
      options_video_rx.can_receive_40mhz = [this]() {
        const int freq = m_gnd_curr_rx_frequency.load();
        return freq > 0 && !m_broadcast_cards.empty() &&
            std::all_of(m_broadcast_cards.begin(), m_broadcast_cards.end(),
                        [freq](const auto& card) {
                          return wifi_card_supports_frequency_channel_width(card, freq, 40);
                        });
      };
      auto primary = std::make_unique<WBStreamRx>(m_wb_txrx, options_video_rx);
      primary->set_video_repair(settings.wb_fast_repair);
      primary->set_auto_rate(settings.wb_auto_rate);
      primary->set_uart_feedback(settings.wb_uart_feedback);
      options_video_rx.send_uart_feedback = {};
      options_video_rx.can_receive_40mhz = {};
      options_video_rx.repair_header.reset();
      primary->set_callback(cb1);
      options_video_rx.radio_port = openhd::VIDEO_SECONDARY_RADIO_PORT;
      auto secondary =
          std::make_unique<WBStreamRx>(m_wb_txrx, options_video_rx);
      secondary->set_callback(cb2);
      if (DIRTY_add_aud_nal) {
        auto block_cb = [this](uint64_t block_idx, int n_fragments_total,
                               int n_fragments_forwarded) {
          static int64_t last_block = 0;
          if (last_block + 1 != block_idx) {
            const int n_missing = block_idx - last_block;
            // m_console->debug("Missing {}",n_missing);
          }
          // m_console->debug("Got {} {}
          // {}",block_idx,n_fragments_total,n_fragments_forwarded);
          last_block = block_idx;
          // m_console->debug("Got {} {}
          // {}",block_idx,n_fragments_total,n_fragments_forwarded);
          /*if(n_fragments_forwarded>2){
              auto aud_buffer=get_h264_aud();
              on_receive_video_data(0,aud_buffer->data(),aud_buffer->size());
          }*/
        };
        primary->set_on_fec_block_done_cb(block_cb);
      }
      m_wb_video_rx_list.push_back(std::move(primary));
      m_wb_video_rx_list.push_back(std::move(secondary));
      WBStreamRx::Options options_audio_rx{};
      options_audio_rx.radio_port = openhd::AUDIO_WIFIBROADCAST_PORT;
      options_audio_rx.enable_fec = false;
      options_audio_rx.enable_threading = true;
      options_audio_rx.packet_queue_size = 16;
      m_wb_audio_rx = std::make_unique<WBStreamRx>(m_wb_txrx, options_audio_rx);
      m_wb_audio_rx->set_callback(cb_audio);
    }
  }
  rebuild_udp_data_stream();
  if (!apply_frequency_and_channel_width_from_settings()) {
    m_console->warn("Configured radio width could not be applied; restoring 20 MHz");
    m_settings->unsafe_get_settings().wb_air_tx_channel_width = 20;
    m_settings->unsafe_get_settings().wb_gnd_rx_channel_width = 20;
    m_gnd_curr_rx_channel_width = 20;
    m_settings->persist();
    apply_frequency_and_channel_width_from_settings();
  }
  apply_txpower();
  if (m_profile.is_ground()) {
    m_management_gnd = std::make_unique<ManagementGround>(m_wb_txrx);
    m_management_gnd->m_tx_header = m_tx_header_1;
    m_management_gnd->start();
    m_gnd_curr_rx_frequency =
        static_cast<int>(m_settings->unsafe_get_settings().wb_frequency);
  } else {
    m_management_air = std::make_unique<ManagementAir>(
        m_wb_txrx, m_settings->get_settings().wb_frequency,
        m_settings->get_settings().wb_air_tx_channel_width);
    m_management_air->m_tx_header = m_tx_header_2;
    m_management_air->start();
  }
  init_ota_stream();
  m_wb_txrx->start_receiving();
  m_work_thread_run = true;
  m_work_thread = std::make_unique<std::thread>(&WBLink::loop_do_work, this);
  std::function<bool(openhd::LinkActionHandler::ScanChannelsParam)> cb_scan =
      [this](openhd::LinkActionHandler::ScanChannelsParam param) {
        return request_start_scan_channels(param);
      };
  openhd::LinkActionHandler::instance().wb_cmd_scan_channels = cb_scan;
  std::function<bool(int, int)> cb_analyze = [this](int channels_to_scan, int scan_profile) {
    return request_start_analyze_channels(channels_to_scan, scan_profile);
  };
  openhd::LinkActionHandler::instance().wb_cmd_analyze_channels = cb_analyze;
  openhd::LinkActionHandler::instance().wb_cmd_apply_radio_settings =
      [this](openhd::LinkActionHandler::RadioSettingsParam radio_settings) {
        return apply_radio_settings(radio_settings);
      };
  if (m_profile.is_air) {
    // MCS is only changed on air
    auto cb_channel = [this](const std::array<int, 18>& rc_channels) {
      m_rc_channel_helper.set_rc_channels(rc_channels);
    };
    openhd::FCRcChannelsHelper::instance().action_on_any_rc_channel_register(
        cb_channel);
  }
  auto cb_arm = [this](bool armed) { update_arming_state(armed); };
  openhd::ArmingStateHelper::instance().register_listener(
      WB_LINK_ARM_CHANGED_TX_POWER_TAG, cb_arm, true);
  std::function<std::vector<uint16_t>(void)> wb_get_supported_channels =
      [this]() {
        std::vector<uint16_t> ret;
        const auto frequencies =
            m_broadcast_cards.at(0).get_supported_frequencies_2G_5G();
        ret.reserve(frequencies.size());
        for (const auto freq : frequencies) {
          ret.push_back(static_cast<uint16_t>(freq));
        }
        return ret;
      };
  openhd::LinkActionHandler::instance().wb_get_supported_channels =
      wb_get_supported_channels;
  m_persistent_logging_listener_id =
      openhd::log::add_persistent_logging_listener([this](bool enabled) {
        if (!m_wb_txrx) return;
        const bool devourer_enabled =
            enabled || m_settings->get_settings().wb_enable_devourer_logging;
        const auto path = devourer_enabled
                              ? openhd::log::prepare_devourer_log(
                                    openhd::log::persistent_log_directory())
                              : std::string{};
        m_wb_txrx->set_devourer_log_path(path);
      });
}

void WBLink::init_ota_stream() {
  const auto* enabled = std::getenv("OPENHD_WB_OTA");
  if (!enabled || std::string_view(enabled) != "1") return;
  WBStreamTx::Options tx{};
  tx.radio_port = m_profile.is_air ? OTA_AIR_TX_RADIO_PORT
                                  : OTA_GROUND_TX_RADIO_PORT;
  tx.enable_fec = false;
  tx.packet_data_queue_size = 16;
  m_wb_ota_tx = std::make_unique<WBStreamTx>(m_wb_txrx, tx, m_tx_header_1);
  m_wb_ota_tx->set_encryption(true);

  m_ota_bridge = std::make_unique<openhd::UDPReceiver>(
      openhd::ADDRESS_LOCALHOST, OTA_BRIDGE_PORT,
      [this](const uint8_t* data, std::size_t size) {
        if (size == 0 || size > OTA_MAX_DATAGRAM ||
            openhd::ArmingStateHelper::instance().is_currently_armed()) {
          return;
        }
        m_wb_ota_tx->try_enqueue_packet(
            std::make_shared<std::vector<uint8_t>>(data, data + size));
      });

  WBStreamRx::Options rx{};
  rx.radio_port = m_profile.is_air ? OTA_GROUND_TX_RADIO_PORT
                                  : OTA_AIR_TX_RADIO_PORT;
  rx.enable_fec = false;
  rx.enable_threading = true;
  rx.packet_queue_size = 32;
  m_wb_ota_rx = std::make_unique<WBStreamRx>(m_wb_txrx, rx);
  m_wb_ota_rx->set_callback([this](const uint8_t* data, int size) {
    if (size > 0 && static_cast<std::size_t>(size) <= OTA_MAX_DATAGRAM &&
        !openhd::ArmingStateHelper::instance().is_currently_armed()) {
      m_ota_bridge->forwardPacketViaUDP(openhd::ADDRESS_LOCALHOST,
                                       OTA_CLIENT_PORT, data, size);
    }
  });
  m_ota_bridge->runInBackground();
}

WBLink::~WBLink() {
  if (m_profile.is_air) openhd::VideoFeedbackPort::air().bind(nullptr);
  if (m_profile.is_air) {
    openhd::LinkActionHandler::instance().wb_legacy_auto_bitrate = nullptr;
    openhd::LinkActionHandler::instance().wb_sync_auto_bitrate = nullptr;
  }
  m_console->debug("WBLink::~WBLink() begin");
  openhd::log::remove_persistent_logging_listener(
      m_persistent_logging_listener_id);
  if (m_work_thread) {
    m_work_thread_run = false;
    if (m_work_thread->joinable()) m_work_thread->join();
  }
  m_management_air = nullptr;
  m_management_gnd = nullptr;
  openhd::FCRcChannelsHelper::instance().action_on_any_rc_channel_register(
      nullptr);
  openhd::ArmingStateHelper::instance().unregister_listener(
      WB_LINK_ARM_CHANGED_TX_POWER_TAG);
  openhd::LinkActionHandler::instance().wb_cmd_scan_channels = nullptr;
  openhd::LinkActionHandler::instance().wb_cmd_analyze_channels = nullptr;
  openhd::LinkActionHandler::instance().wb_cmd_apply_radio_settings = nullptr;
  m_wb_txrx->stop_receiving();
  // stop all the receiver/transmitter instances, after that, give card back to
  // network manager
  m_wb_ota_rx.reset();
  m_ota_bridge.reset();
  m_wb_ota_tx.reset();
  m_wb_tele_rx.reset();
  m_wb_tele_tx.reset();
  m_wb_video_tx_list.resize(0);
  m_wb_video_rx_list.resize(0);
  m_wb_audio_tx.reset();
  m_wb_audio_rx.reset();
  m_wb_udp_data_tx.reset();
  m_wb_udp_data_rx.reset();
  m_wb_txrx = nullptr;
  wifi::commandhelper::cleanup_openhd_driver_overrides();
  m_console->debug("WBLink::~WBLink() end");
}

int get_atomic_value(const std::atomic<int>& atomic_val) {
  return atomic_val.load();
}

int16_t clamp_to_int16(int value) {
  return static_cast<int16_t>(
      std::clamp(value, static_cast<int>(std::numeric_limits<int16_t>::min()),
                 static_cast<int>(std::numeric_limits<int16_t>::max())));
}

int8_t clamp_to_int8(int value) {
  return static_cast<int8_t>(
      std::clamp(value, static_cast<int>(std::numeric_limits<int8_t>::min()),
                 static_cast<int>(std::numeric_limits<int8_t>::max())));
}

int WBLink::get_configured_tx_mcs_index() const {
  const int automatic = m_auto_mcs.load();
  if (m_profile.is_air && automatic >= 0) return automatic;
  const auto settings = m_settings->snapshot();
  return m_profile.is_air ? static_cast<int>(settings.wb_air_mcs_index)
                          : static_cast<int>(settings.wb_gnd_uplink_mcs_index);
}

bool WBLink::request_set_frequency(int frequency) {
  m_console->debug("request_set_frequency {}", frequency);
  if (m_settings->get_settings().wb_enable_fhss) {
    m_console->warn("Disable FHSS before changing the fixed/home frequency");
    return false;
  }
  if (m_profile.is_ground()) {
    if (m_gnd_curr_rx_frequency.load() == frequency) {
      // The RECEIVED packet can beat QOpenHD's local fallback update. Do not
      // arm a stale fallback when ground has already followed air.
      m_gnd_pending_frequency = -1;
      return true;
    }
    const int channel_width =
        m_management_gnd &&
                (m_management_gnd->m_air_reported_curr_channel_width == 10 ||
                 m_management_gnd->m_air_reported_curr_channel_width == 20 ||
                 m_management_gnd->m_air_reported_curr_channel_width == 40)
            ? m_management_gnd->m_air_reported_curr_channel_width.load()
            : m_gnd_curr_rx_channel_width.load();
    if (!openhd::wb::validate_frequency_change(
            frequency, channel_width, m_broadcast_cards, m_console)) {
      return false;
    }
    // Check whether air is reachable via the management link.
    const int last_mgmt_ts =
        m_management_gnd ? m_management_gnd->get_last_received_packet_ts_ms()
                         : 0;
    const int mgmt_age_ms =
        openhd::util::steady_clock_time_epoch_ms() - last_mgmt_ts;
    const bool air_link_alive = last_mgmt_ts > 0 && mgmt_age_ms < 2000;
    if (air_link_alive) {
      // Air is present: arm the pending target. Air will receive its own
      // MAVLink param and send RECEIVED management packets that trigger the
      // actual switch on ground.
      m_gnd_pending_channel_width = channel_width;
      m_gnd_pending_frequency = frequency;
      m_gnd_pending_frequency_since_ms =
          openhd::util::steady_clock_time_epoch_ms();
      m_console->info(
          "Ground armed frequency change fallback for {}@{}MHz",
          frequency, channel_width);
      return true;
    }
    // No air link — apply the frequency change directly on ground.
    // There is nothing to synchronize with, so we switch immediately,
    // persist the setting, and do NOT arm the rollback monitor (no air
    // means no valid RX packets, so rollback would always revert).
    m_console->info(
        "No air link; ground applying frequency directly {}@{}MHz",
        frequency, channel_width);
    auto work_item = std::make_shared<WorkItem>(
        fmt::format("GND_SET_FREQ:{}", frequency),
        [this, frequency, channel_width]() {
          const bool applied = apply_frequency_and_channel_width(
              frequency, channel_width,
              openhd::DEFAULT_GND_RX_CHANNEL_WIDTH);
          if (applied) {
            m_gnd_curr_rx_frequency = frequency;
            m_gnd_curr_rx_channel_width = channel_width;
            m_settings->unsafe_get_settings().wb_frequency = frequency;
            m_settings->unsafe_get_settings().wb_gnd_rx_channel_width =
                channel_width;
            m_settings->persist();
            m_console->info("Ground frequency applied and persisted {}@{}MHz",
                            frequency, channel_width);
          } else {
            m_console->warn("Ground failed to apply frequency {}@{}MHz",
                            frequency, channel_width);
          }
        },
        std::chrono::steady_clock::now());
    return try_schedule_work_item(work_item);
  }
  const int current_channel_width =
      static_cast<int>(m_settings->get_settings().wb_air_tx_channel_width);
  if (!openhd::wb::validate_frequency_change(
          frequency, current_channel_width, m_broadcast_cards, m_console)) {
    return false;
  }
  if (OHDPlatform::instance().is_x20() && frequency < 5180) {
    m_console->warn("X20 only supports 5G");
    return false;
  }
  return schedule_air_channel_change(frequency, current_channel_width);
}

bool WBLink::schedule_air_channel_change(int frequency, int channel_width,
                                         bool automatic) {
  if (!openhd::wb::validate_frequency_change(
          frequency, channel_width, m_broadcast_cards, m_console)) return false;
  auto work_item = std::make_shared<WorkItem>(
      fmt::format("SET_FREQ:{}", frequency),
      [this, frequency, channel_width, automatic]() {
        const auto settings_before = m_settings->snapshot();
        const int previous_frequency = settings_before.wb_frequency;
        const int previous_width = settings_before.wb_air_tx_channel_width;
        if (previous_frequency == frequency && previous_width == channel_width) {
          return;
        }
        m_air_close_video_in = true;
        const uint32_t transaction_id =
            m_management_air->begin_frequency_change(frequency, channel_width);
        const auto received_burst_deadline = std::chrono::steady_clock::now() +
                                             FREQUENCY_RECEIVED_BURST_TIMEOUT;
        while (std::chrono::steady_clock::now() < received_burst_deadline &&
               !m_management_air->frequency_received_burst_sent(
                   transaction_id)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!m_management_air->frequency_received_burst_sent(transaction_id)) {
          m_console->warn(
              "Frequency transaction {} could not send its five RECEIVED "
              "packets; "
              "staying on {}MHz",
              transaction_id, previous_frequency);
          m_management_air->finish_frequency_change(
              transaction_id, false, previous_frequency);
          if (m_adaptive_pending_target.load() == frequency) {
            m_adaptive_pending_target = -1;
            m_adaptive_pending_previous = -1;
          }
          m_air_close_video_in = false;
          return;
        }
        const bool applied = apply_frequency_and_channel_width(
            frequency, channel_width, channel_width);
        if (!applied) {
          m_console->warn(
              "Frequency transaction {} failed to apply {}MHz on air; "
              "rolling back to {}MHz",
              transaction_id, frequency, previous_frequency);
          m_management_air->finish_frequency_change(
              transaction_id, false, previous_frequency);
          apply_frequency_and_channel_width(previous_frequency, previous_width,
                                            previous_width);
          if (m_adaptive_pending_target.load() == frequency) {
            m_adaptive_pending_target = -1;
            m_adaptive_pending_previous = -1;
          }
          m_air_close_video_in = false;
          return;
        }
        m_management_air->finish_frequency_change(transaction_id, true,
                                                  previous_frequency);
        auto& current = m_settings->unsafe_get_settings();
        if (automatic && !current.wb_manual_width)
          current.wb_manual_width = previous_width;
        if (!automatic || channel_width == current.wb_manual_width)
          current.wb_manual_width = 0;
        current.wb_air_tx_channel_width = channel_width;
        current.wb_frequency = frequency;
        if (!automatic) m_settings->persist();
        apply_txpower();
        m_rate_adjustment_frequency_changed = true;
        if (m_adaptive_pending_target.load() == frequency) {
          m_adaptive_air_switch_state.active = true;
          m_adaptive_air_switch_state.previous_frequency =
              m_adaptive_pending_previous.load();
          m_adaptive_air_switch_state.attempted_frequency = frequency;
          m_adaptive_air_switch_state.baseline_count_p_valid =
              m_wb_txrx->get_rx_stats().count_p_valid;
          m_adaptive_air_switch_state.switch_tp =
              std::chrono::steady_clock::now();
          m_adaptive_pending_target = -1;
          m_adaptive_pending_previous = -1;
          m_adaptive_last_switch_tp = std::chrono::steady_clock::now();
          reset_adaptive_channel_selection();
        }
        m_air_close_video_in = false;
        m_console->info("Frequency transaction {} switched air to {}MHz",
                        transaction_id, frequency);
      },
      std::chrono::steady_clock::now());
  return try_schedule_work_item(work_item);
}

bool WBLink::request_set_air_tx_channel_width(int channel_width) {
  assert(m_profile.is_air);  // Channel width is only ever changed on air
  m_console->debug("request_set_air_tx_channel_width {}", channel_width);
  if (m_settings->get_settings().wb_enable_fhss) {
    m_console->warn("Disable FHSS before changing channel width");
    return false;
  }
  if (!openhd::wb::validate_air_channel_width_change(
          channel_width, m_broadcast_cards.at(0), m_console)) {
    return false;
  }
  return schedule_air_channel_change(m_settings->get_settings().wb_frequency,
                                     channel_width);
}

bool WBLink::request_set_ground_rx_channel_width(int channel_width) {
  if (m_profile.is_air) {
    return false;
  }
  m_console->debug("request_set_ground_rx_channel_width {}", channel_width);
  if (m_settings->get_settings().wb_enable_fhss) {
    m_console->warn("Disable FHSS before changing channel width");
    return false;
  }
  if (!openhd::wb::validate_air_channel_width_change(
          channel_width, m_broadcast_cards.at(0), m_console)) {
    return false;
  }
  auto work_item = std::make_shared<WorkItem>(
      fmt::format("SET_GND_CHWIDTH:{}", channel_width),
      [this, channel_width]() {
        const int previous_frequency =
            m_gnd_curr_rx_frequency > 0
                ? m_gnd_curr_rx_frequency.load()
                : static_cast<int>(m_settings->get_settings().wb_frequency);
        const int previous_channel_width = m_gnd_curr_rx_channel_width.load();
        const bool switched = apply_frequency_and_channel_width(
            previous_frequency, channel_width, openhd::DEFAULT_GND_RX_CHANNEL_WIDTH);
        if (switched) {
          m_gnd_curr_rx_channel_width = channel_width;
          m_settings->unsafe_get_settings().wb_gnd_rx_channel_width = channel_width;
          m_settings->persist();
          gnd_note_channel_switch_attempt(previous_frequency,
                                          previous_channel_width,
                                          previous_frequency, channel_width);
        } else {
          m_console->warn("Ground width change failed; retaining {} MHz", previous_channel_width);
          apply_frequency_and_channel_width(previous_frequency, previous_channel_width,
                                            openhd::DEFAULT_GND_RX_CHANNEL_WIDTH);
        }
      },
      std::chrono::steady_clock::now());
  return try_schedule_work_item(work_item);
}

bool WBLink::request_set_tx_power_mw(int card_idx, int tx_power_mw,
                                     bool armed) {
  m_console->debug("request_set_tx_power_mw card_idx:{} {}mW", card_idx,
                   tx_power_mw);
  if (!(openhd::is_valid_tx_power_milli_watt(tx_power_mw) ||
        (armed && tx_power_mw == 0))) {
    m_console->warn("Invalid tx power:{}mW", tx_power_mw);
    return false;
  }
  if (card_idx < 0 || card_idx >= openhd::MAX_WIFI_CARDS) {
    m_console->warn("Invalid card idx {}", card_idx);
    return false;
  }
  auto tag = fmt::format("SET_TX_POWER_MW_C{}_{}:{}", card_idx,
                         armed ? "ARMED" : "DISARMED", tx_power_mw);
  auto work_item = std::make_shared<WorkItem>(
      tag,
      [this, card_idx, tx_power_mw, armed]() {
        auto& s = m_settings->unsafe_get_settings();
        if (s.wb_tx_power_mw_per_card.size() <= card_idx) {
          // Should not happen if initialized correctly
          return;
        }
        if (armed) {
          s.wb_tx_power_mw_armed_per_card[card_idx] = tx_power_mw;
        } else {
          s.wb_tx_power_mw_per_card[card_idx] = tx_power_mw;
        }
        m_settings->persist();
        m_request_apply_tx_power = true;
      },
      std::chrono::steady_clock::now());
  return try_schedule_work_item(work_item);
}

bool WBLink::request_set_tx_power_rtl8812au(int card_idx,
                                            int tx_power_index_override,
                                            bool armed) {
  m_console->warn("request_set_tx_power_rtl8812au card_idx:{} {}index",
                  card_idx, tx_power_index_override);
  if (!openhd::validate_wb_rtl8812au_tx_pwr_idx_override(
          tx_power_index_override)) {
    return false;
  }
  if (card_idx < 0 || card_idx >= openhd::MAX_WIFI_CARDS) {
    m_console->warn("Invalid card idx {}", card_idx);
    return false;
  }
  auto tag = fmt::format("SET_TX_POWER_INDEX_C{}_{}:{}", card_idx,
                         armed ? "ARMED" : "DISARMED", tx_power_index_override);
  auto work_item = std::make_shared<WorkItem>(
      tag,
      [this, card_idx, tx_power_index_override, armed]() {
        auto& s = m_settings->unsafe_get_settings();
        if (s.wb_tx_power_idx_per_card.size() <= card_idx) {
          return;
        }
        if (armed) {
          s.wb_tx_power_idx_armed_per_card[card_idx] = tx_power_index_override;
        } else {
          s.wb_tx_power_idx_per_card[card_idx] = tx_power_index_override;
        }
        m_settings->persist();
        m_request_apply_tx_power = true;
      },
      std::chrono::steady_clock::now());
  return try_schedule_work_item(work_item);
}

bool WBLink::request_set_air_mcs_index(int mcs_index) {
  assert(m_profile.is_air);
  m_console->debug("set_air_mcs_index {}", mcs_index);
  if (!openhd::wb::validate_air_mcs_index_change(
          mcs_index, m_broadcast_cards.at(0), m_console)) {
    return false;
  }
  auto tag = fmt::format("SET_AIR_MCS:{}", mcs_index);
  auto work_item = std::make_shared<WorkItem>(
      tag,
      [this, mcs_index]() {
        // A deliberate local setting can release fallback even if Ground
        // was switched off before it could send a manual-mode heartbeat.
        m_auto_rate = {};
        m_settings->unsafe_get_settings().wb_air_mcs_index = mcs_index;
        m_settings->persist();
        m_request_apply_tx_mcs_index = true;
      },
      std::chrono::steady_clock::now());
  return try_schedule_work_item(work_item);
}

bool WBLink::request_set_ground_mcs_index(int mcs_index) {
  if (m_profile.is_air) {
    return false;
  }
  m_console->debug("set_ground_mcs_index {}", mcs_index);
  const auto& tx_card = m_broadcast_cards.at(0);
  if (!openhd::is_valid_mcs_index(mcs_index)) {
    m_console->warn("Invalid mcs index{}", mcs_index);
    return false;
  }
  if (!wifi_card_supports_variable_mcs(tx_card) &&
      mcs_index != openhd::WB_GND_UPLINK_MCS_INDEX) {
    m_console->warn(
        "Card doesn't support variable MCS, only {} is allowed on ground",
        openhd::WB_GND_UPLINK_MCS_INDEX);
    return false;
  }
  auto tag = fmt::format("SET_GND_MCS:{}", mcs_index);
  auto work_item = std::make_shared<WorkItem>(
      tag,
      [this, mcs_index]() {
        m_settings->unsafe_get_settings().wb_gnd_uplink_mcs_index = mcs_index;
        m_settings->persist();
        m_request_apply_tx_mcs_index = true;
      },
      std::chrono::steady_clock::now());
  return try_schedule_work_item(work_item);
}
bool WBLink::set_air_video_fec_percentage(int fec_percentage) {
  m_console->debug("set_air_video_fec_percentage {}", fec_percentage);
  if (!openhd::is_valid_fec_percentage(fec_percentage)) return false;
  m_settings->unsafe_get_settings().wb_video_fec_percentage = fec_percentage;
  m_settings->persist();
  // The next rate adjustment will adjust the bitrate accordingly
  return true;
}
bool WBLink::set_air_enable_wb_video_variable_bitrate(int value) {
  assert(m_profile.is_air);
  if (!openhd::validate_yes_or_no(value)) return false;
  // value is read in regular intervals.
  m_settings->unsafe_get_settings().enable_wb_video_variable_bitrate = value;
  m_settings->persist();
  openhd::LinkActionHandler::instance().set_video_auto_bitrate(value != 0);
  if (value == 0) {
    openhd::bandwidth::Store::instance().disable(openhd::bandwidth::Transport::WiFiBroadcast);
    openhd::LinkActionHandler::instance().action_request_bitrate_change_handle(
        {0, true, openhd::bandwidth::Transport::WiFiBroadcast, false});
  }
  return true;
}

bool WBLink::set_air_max_fec_block_size_for_platform(int value) {
  m_settings->unsafe_get_settings().wb_max_fec_block_size = value;
  m_settings->persist();
  return true;
}

bool WBLink::set_air_wb_video_rate_for_mcs_adjustment_percent(int value) {
  if (value <= 5 || value > 1000) return false;
  m_settings->unsafe_get_settings().wb_video_rate_for_mcs_adjustment_percent =
      value;
  m_settings->persist();
  return true;
}
bool WBLink::set_dev_air_set_high_retransmit_count(int value) {
  assert(m_profile.is_air);
  if (!openhd::validate_yes_or_no(value)) return false;
  m_settings->unsafe_get_settings().wb_dev_air_set_high_retransmit_count =
      value;
  m_settings->persist();
  m_tx_header_1->update_set_flag_tx_no_ack(!value);
  return true;
}
bool WBLink::request_start_scan_channels(
    openhd::LinkActionHandler::ScanChannelsParam scan_channels_params) {
  if (scan_channels_params.use_nexmon &&
      (!openhd::NexmonScout::installed() ||
       !(scan_channels_params.channel_widths_mask &
         (openhd::LinkActionHandler::scan_channel_width_bit(20) |
          openhd::LinkActionHandler::scan_channel_width_bit(40))))) {
    m_console->warn("Passive scan requires Nexmon and a 20/40 MHz scan width");
    return false;
  }
  auto work_item = std::make_shared<WorkItem>(
      "SCAN_CHANNELS",
      [this, scan_channels_params]() {
        perform_channel_scan(scan_channels_params);
      },
      std::chrono::steady_clock::now());
  return try_schedule_work_item(work_item);
}

bool WBLink::request_start_analyze_channels(int channels_to_scan, int scan_profile) {
  if(channels_to_scan<0 || channels_to_scan>2 || scan_profile<0 || scan_profile>2) return false;
  if(m_profile.is_air) {
    const auto esp=m_settings->get_settings().wb_enable_esp_analyse ? openhd::latest_esp_analysis() : std::nullopt;
    if(!esp) {
      m_console->warn("Air channel analysis requires a connected ESP analyser");
      return false;
    }
    const auto& card=m_broadcast_cards.at(0);
    const auto allowed=channels_to_scan==2 ? openhd::frequencies_to_channels(card.supported_frequencies_5G) :
        openhd::wb::get_analyze_channels_frequencies(card,channels_to_scan);
    if(std::none_of(allowed.begin(),allowed.end(),[&](const auto& channel) {
      return std::any_of(esp->channels.begin(),esp->channels.end(),[&](const auto& c){return c.frequency_mhz==channel.frequency;});
    })) {
      m_console->warn("Air ESP analysis has no fresh measurements in the requested band");
      return false;
    }
  }
  auto work_item = std::make_shared<WorkItem>(
      "ANALYZE_CHANNELS",
      [this, channels_to_scan, scan_profile]() {
        openhd::LinkActionHandler::instance().reset_analyze_results();
        perform_channel_analyze(channels_to_scan, scan_profile);
      },
      std::chrono::steady_clock::now());
  return try_schedule_work_item(work_item);
}

bool WBLink::request_set_tx_power_level(int level) {
  if (!is_valid_power_level(level)) {
    m_console->warn("Invalid tx power level: {}", level);
    return false;
  }
  m_settings->unsafe_get_settings().wb_tx_power_level = level;
  m_settings->persist();
  m_request_apply_tx_power = true;
  return true;
}

bool WBLink::apply_radio_settings(
    openhd::LinkActionHandler::RadioSettingsParam radio_settings) {
  if (radio_settings.mcs_via_rc_channel > 18 ||
      radio_settings.bw_via_rc_channel > 18 ||
      radio_settings.tx_mode_via_rc_channel > 18) {
    m_console->warn("Invalid RC channel in radio settings");
    return false;
  }

  auto& settings = m_settings->unsafe_get_settings();
  const bool bandwidth_channel_changed = settings.wb_bw_via_rc_channel != radio_settings.bw_via_rc_channel;
  settings.wb_enable_rc_openhd_control =
      radio_settings.enable_rc_openhd_control;
  settings.wb_mcs_index_via_rc_channel = radio_settings.mcs_via_rc_channel;
  settings.wb_bw_via_rc_channel = radio_settings.bw_via_rc_channel;
  settings.wb_tx_mode_via_rc_channel = radio_settings.tx_mode_via_rc_channel;
  m_settings->persist();

  if (bandwidth_channel_changed) m_pending_rc_channel_width = 0;
  if (settings.wb_tx_mode_via_rc_channel == openhd::WB_TX_MODE_VIA_RC_CHANNEL_OFF &&
      m_rc_tx_mode_override.exchange(-1) != -1) {
    re_enable_injection_unless_user_passive_mode_enabled();
    m_request_apply_tx_power = true;
  }
  return true;
}

bool WBLink::apply_frequency_and_channel_width(int frequency,
                                               int channel_width_rx,
                                               int channel_width_tx,
                                               bool keep_tx_passive) {
  if (channel_width_rx == 5 || channel_width_tx == 5) {
    m_console->warn("5 MHz channel width is temporarily disabled");
    return false;
  }
  // Let the selected backend attempt 10 MHz on every radio. Its channel
  // setter reports an actual apply failure and the caller retains rollback.
  // Channel management and rollback callers retain the kernel's 20 MHz
  // uplink convention. Normalize every Devourer ground retune here.
  if (m_profile.is_ground() && m_wb_txrx->uses_devourer())
    channel_width_tx = channel_width_rx;
  m_console->debug("apply_frequency_and_channel_width {}Mhz RX:{}Mhz TX:{}Mhz",
                   frequency, channel_width_rx, channel_width_tx);
  // Weird bug hunting - I hope this makes the driver less likely too crash
  // Temporarily stop injecting packets
  m_wb_txrx->set_passive_mode(true);
  std::this_thread::sleep_for(std::chrono::milliseconds(
      100));  // Dirty - wait for any tx packets to drain
  const auto res = m_wb_txrx->uses_devourer()
                       ? m_wb_txrx->set_devourer_channel(frequency,
                                                        channel_width_rx)
                       : openhd::wb::set_frequency_and_channel_width_for_all_cards(
                             frequency, channel_width_rx, m_broadcast_cards,
                             m_profile.is_air);
  if (!res) {
    if (!keep_tx_passive) re_enable_injection_unless_user_passive_mode_enabled();
    return false;
  }
  m_tx_header_1->update_channel_width(channel_width_tx);
  // Keep management/session-key packets on 20MHz (if possible) to allow re-sync after BW changes.
  // Narrowband management must use the same baseband clock as data.
  const int management_channel_width =
      m_wb_txrx->uses_devourer() && m_profile.is_ground()
          ? channel_width_tx
          : channel_width_tx < openhd::DEFAULT_GND_RX_CHANNEL_WIDTH
          ? channel_width_tx
          : openhd::DEFAULT_GND_RX_CHANNEL_WIDTH;
  m_tx_header_2->update_channel_width(management_channel_width);
  m_wb_txrx->tx_reset_stats();
  m_wb_txrx->rx_reset_stats();
  if (!keep_tx_passive) re_enable_injection_unless_user_passive_mode_enabled();
  return res;
}

bool WBLink::apply_frequency_and_channel_width_from_settings() {
  const auto settings = m_settings->snapshot();
  const int center_frequency = settings.wb_frequency;
  uint8_t channel_width_rx = -1;
  uint8_t channel_width_tx = -1;
  if (m_profile.is_air) {
    // Solved: can we send in 40Mhz but listen in 20Mhz ? NO
    // But we can obviously receive 20Mhz packets while in 40Mhz mode
    channel_width_tx = static_cast<int>(settings.wb_air_tx_channel_width);
    channel_width_rx = channel_width_tx;
  } else {
    // Devourer uses the tuned width for uplink; kernel injection stays at
    // 20 MHz. Listen at the configured width until air reports its width.
    channel_width_rx = m_gnd_curr_rx_channel_width;
    channel_width_tx = m_wb_txrx->uses_devourer() ? channel_width_rx : 20;
  }
  const auto res = apply_frequency_and_channel_width(
      center_frequency, channel_width_rx, channel_width_tx);
  return res;
}

void WBLink::apply_txpower() {
  const bool armed = m_is_armed.load();
  const auto settings = m_settings->snapshot();
  const int rc_tx_mode_override = m_rc_tx_mode_override.load();
  const bool rc_tx_mode_pit =
      m_profile.is_air && rc_tx_mode_override ==
      static_cast<int>(openhd::wb::RCChannelHelper::TxMode::PIT);
  const auto before = std::chrono::steady_clock::now();
  const bool use_power_levels =
      is_valid_power_level(settings.wb_tx_power_level);
  const auto sysutil_profiles =
      use_power_levels ? load_sysutil_power_profiles()
                       : std::unordered_map<std::string, SysutilPowerProfile>{};
  bool applied_first = false;
  uint32_t applied_mw = 0;
  uint32_t applied_idx = 0;
  for (int i = 0; i < m_broadcast_cards.size(); i++) {
    // We rely on the cards being in a stable order here (which they are)
    // The settings vectors are sized to MAX_WIFI_CARDS (4)
    if (i >= settings.wb_tx_power_mw_per_card.size()) {
      m_console->error("Card index out of bounds for settings");
      break;
    }

    uint32_t card_pwr_mw = settings.wb_tx_power_mw_per_card.at(i);
    uint32_t card_pwr_idx = settings.wb_tx_power_idx_per_card.at(i);
    const bool pit_active = rc_tx_mode_pit ||
        (m_profile.is_air && rc_tx_mode_override < 0 && settings.wb_pit_mode && !armed);
    const int power_level = openhd::effective_tx_power_level(
        m_profile.is_air, settings.wb_tx_power_level, pit_active,
        m_wb_txrx->uses_devourer(), settings.wb_air_tx_channel_width);

    if (armed) {
      if (settings.wb_tx_power_mw_armed_per_card.at(i) !=
          openhd::WIFI_TX_POWER_MILLI_WATT_ARMED_DISABLED) {
        card_pwr_mw = settings.wb_tx_power_mw_armed_per_card.at(i);
      }
      if (settings.wb_tx_power_idx_armed_per_card.at(i) !=
          openhd::RTL8812AU_TX_POWER_INDEX_ARMED_DISABLED) {
        card_pwr_idx = settings.wb_tx_power_idx_armed_per_card.at(i);
      }
    }

    if (rc_tx_mode_pit && !use_power_levels) {
      card_pwr_mw = 10;
      card_pwr_idx = 0;
    }

    if (use_power_levels) {
      const auto& card = m_broadcast_cards.at(i);
      auto it = sysutil_profiles.find(card.device_name);
      if (it != sysutil_profiles.end()) {
        const auto& profile = it->second;
        const auto mode = resolve_power_mode(profile, card);
        if (mode != "FIXED") {
          bool use_index = (mode == "INDEX" || mode == "POWERINDEX");
          if (use_index && !card_uses_tx_power_index(card)) {
            use_index = false;
          }
          const int value = power_level_to_value(profile, power_level);
          if (is_valid_power_value(value, use_index)) {
            if (use_index) {
              card_pwr_idx = static_cast<uint32_t>(value);
            } else {
              card_pwr_mw = static_cast<uint32_t>(value);
            }
          } else {
            m_console->warn(
                "Invalid sysutil power target {} value {} for card {}",
                power_level, value, card.device_name);
          }
        }
      } else {
        m_console->debug("Sysutil power profile missing for card {}",
                         m_broadcast_cards.at(i).device_name);
      }
    }

    // Special logic for Air unit 40Mhz power reduction
    if (m_profile.is_air && !m_wb_txrx->uses_devourer()) {
      if ((m_broadcast_cards.at(i).type == WiFiCardType::OPENHD_RTL_88X2AU ||
           m_broadcast_cards.at(i).type ==
               WiFiCardType::DEVOURER_RTL8812A) &&
          card_pwr_idx > 50 && settings.wb_air_tx_channel_width == 40) {
        m_console->debug("Reducing TX power to 50 tpi due to 40Mhz for card {}",
                         i);
        card_pwr_idx = 50;
      }
    }

    // Apply the power setting to this specific card
    if (m_wb_txrx->uses_devourer()) {
      const bool diagnose = openhd::log::persistent_logging_enabled();
      const auto power_log = openhd::log::create_or_get("power");
      if (diagnose) {
        power_log->info(
            "power-diag-v1 role={} card={} iface={} configured_freq_mhz={} configured_air_bw={} "
            "selected_level={} effective_level={} pit_setting={} armed={} rc_mode={} before: {}",
            m_profile.is_air ? "Air" : "Ground", i,
            m_broadcast_cards.at(i).device_name, settings.wb_frequency,
            settings.wb_air_tx_channel_width, settings.wb_tx_power_level,
            power_level, settings.wb_pit_mode, armed, rc_tx_mode_override,
            m_wb_txrx->get_devourer_tx_power_diagnostics(i));
      }
      int offset_qdb = devourer_power_offset_qdb(power_level);
      const int applied_qdb =
          m_wb_txrx->set_devourer_tx_power_level(i, power_level, offset_qdb);
      if (diagnose) {
        power_log->info(
            "power-diag-v1 role={} card={} selected_level={} effective_level={} "
            "normal_offset_qdb={} returned_offset_qdb={} after: {}",
            m_profile.is_air ? "Air" : "Ground", i,
            settings.wb_tx_power_level, power_level, offset_qdb, applied_qdb,
            m_wb_txrx->get_devourer_tx_power_diagnostics(i));
      }
      if (power_level > openhd::WB_TX_POWER_LEVEL_MAX_NORMAL) {
        m_console->debug(
            "Devourer card {} TX power target {}%: overdrive applied {} qdB",
            i, power_level, applied_qdb);
      } else {
        m_console->debug(
            "Devourer card {} TX power target {}%: requested {} qdB, applied {} qdB",
            i, power_level, offset_qdb, applied_qdb);
      }
    } else {
      openhd::wb::set_tx_power_for_card(card_pwr_mw, card_pwr_idx,
                                        m_broadcast_cards.at(i));
    }
    if (!applied_first) {
      applied_mw = card_pwr_mw;
      applied_idx = card_pwr_idx;
      applied_first = true;
    }
  }
  if (applied_first) {
    m_curr_tx_power_mw = applied_mw;
    m_curr_tx_power_idx = applied_idx;
  }
  const auto delta = std::chrono::steady_clock::now() - before;
  m_console->debug("Changing tx power took {}", MyTimeHelper::R(delta));
}

#pragma clang diagnostic push
#pragma ide diagnostic ignored "performance-unnecessary-value-param"
void WBLink::update_udp_data_rate_limit() {
  if (!m_wb_udp_data_tx) return;
  const auto settings = m_settings->snapshot();
  int cap = 0;
  int available = m_max_total_rate_for_current_wifi_config_kbits.load();
  if (available <= 0 && !m_broadcast_cards.empty()) {
    const int channel_width = m_profile.is_air
                                  ? settings.wb_air_tx_channel_width
                                  : m_gnd_curr_rx_channel_width.load();
    const int mcs = m_profile.is_air ? get_configured_tx_mcs_index()
                                     : settings.wb_gnd_uplink_mcs_index;
    available = openhd::wb::calculate_bitrate_for_wifi_config_kbits(
        m_broadcast_cards.front(), settings.wb_frequency, channel_width, mcs,
        100, false);
  }
  if (available > 0) {
    // FEC consumes radio capacity too. Convert the allocated on-air budget to
    // an application payload ceiling so the plugin cannot starve video/control.
    cap = available * settings.wb_udp_data_link_budget_percent / 100;
    cap = cap * 100 / (100 + settings.wb_udp_data_fec_percentage);
  }
  if (settings.wb_udp_data_max_bitrate_kbits > 0) {
    cap = cap > 0 ? std::min(cap, settings.wb_udp_data_max_bitrate_kbits)
                  : settings.wb_udp_data_max_bitrate_kbits;
  }
  // Until the first RF-rate calculation, use a conservative ceiling.
  if (cap <= 0) cap = 256;
  m_wb_udp_data_tx->set_max_payload_bitrate_kbits(cap);
}

void WBLink::rebuild_udp_data_stream() {
  m_wb_udp_data_tx.reset();
  m_wb_udp_data_rx.reset();
  const auto settings = m_settings->snapshot();
  if (!settings.wb_udp_data_enabled || !m_wb_txrx) return;

  WBStreamTx::Options tx_options{};
  tx_options.dequeue_thread_max_realtime =
      !OHDPlatform::instance().is_luckfox_pico();
  tx_options.enable_fec = true;
  tx_options.radio_port = openhd::UDP_DATA_WIFIBROADCAST_PORT;
  tx_options.default_packet_type = WB_PACKET_TYPE_DATA;
  tx_options.block_data_queue_size = 8;
  m_wb_udp_data_tx = std::make_unique<WBDataStreamTxUDP>(
      m_wb_txrx, tx_options, 4, settings.wb_udp_data_input_port,
      settings.wb_udp_data_fec_percentage, 256, m_tx_header_1,
      [](std::size_t bytes) {
        openhd::link_usage::Registry::instance().record(
            "WIFIBROADCAST", openhd::link_usage::Category::CustomData, bytes);
      });
  m_wb_udp_data_tx->wb_tx->set_encryption(true);

  WBStreamRx::Options rx_options{};
  rx_options.enable_fec = true;
  rx_options.enable_threading = true;
  rx_options.packet_queue_size = 64;
  rx_options.radio_port = openhd::UDP_DATA_WIFIBROADCAST_PORT;
  m_wb_udp_data_rx = std::make_unique<WBDataStreamRxUDP>(
      m_wb_txrx, rx_options, settings.wb_udp_data_output_port);
  update_udp_data_rate_limit();
  m_console->info(
      "UDP datalink enabled: localhost:{} -> radio -> localhost:{}, FEC {}%, "
      "budget {}%",
      settings.wb_udp_data_input_port, settings.wb_udp_data_output_port,
      settings.wb_udp_data_fec_percentage,
      settings.wb_udp_data_link_budget_percent);
}

std::vector<openhd::Setting> WBLink::get_all_settings() {
  using namespace openhd;
  std::vector<openhd::Setting> ret{};
  const auto settings = m_settings->snapshot();

  // Always show N_CARDS
  const int n_rx_cards = static_cast<int>(m_broadcast_cards.size());
  ret.push_back(openhd::create_read_only_int("WB_N_CARDS", n_rx_cards));

  for (int i = 0; i < MAX_WIFI_CARDS; i++) {
    int card_type_int = wifi_card_type_to_int(WiFiCardType::UNKNOWN);
    if (i < m_broadcast_cards.size()) {
      card_type_int = wifi_card_type_to_int(m_broadcast_cards.at(i).type);
    }
    ret.push_back(openhd::create_read_only_int(fmt::format("CARD_TYPE_{}", i),
                                               card_type_int));
  }
  auto change_freq = openhd::IntSetting{
      (int)settings.wb_frequency,
      [this](std::string, int value) { return request_set_frequency(value); }};
  change_freq.get_callback = [this]() {
    return m_settings->unsafe_get_settings().wb_frequency;
  };
  ret.push_back(Setting{WB_FREQUENCY, change_freq});
  if (m_profile.is_ground()) {
    auto change_wb_channel_width = openhd::IntSetting{
        (int)m_gnd_curr_rx_channel_width.load(),
        [this](std::string, int value) {
          return request_set_ground_rx_channel_width(value);
        }};
    change_wb_channel_width.get_callback = [this]() {
      return m_gnd_curr_rx_channel_width.load();
    };
    ret.push_back(Setting{WB_CHANNEL_WIDTH, change_wb_channel_width});
    auto change_wb_ground_mcs_index =
        openhd::IntSetting{(int)settings.wb_gnd_uplink_mcs_index,
                           [this](std::string, int value) {
                             return request_set_ground_mcs_index(value);
                           }};
    change_wb_ground_mcs_index.get_callback = [this]() {
      return m_settings->unsafe_get_settings().wb_gnd_uplink_mcs_index;
    };
    ret.push_back(Setting{WB_MCS_INDEX, change_wb_ground_mcs_index});
  }
  if (m_profile.is_air) {
    // MCS is only changeable on air
    auto change_wb_air_mcs_index = openhd::IntSetting{
        (int)settings.wb_air_mcs_index, [this](std::string, int value) {
          return request_set_air_mcs_index(value);
        }};
    change_wb_air_mcs_index.get_callback = [this]() {
      return get_configured_tx_mcs_index();
    };
    ret.push_back(Setting{WB_MCS_INDEX, change_wb_air_mcs_index});
    // Channel width is only changeable on the air
    auto change_wb_channel_width = openhd::IntSetting{
        (int)settings.wb_air_tx_channel_width, [this](std::string, int value) {
          return request_set_air_tx_channel_width(value);
        }};
    change_wb_channel_width.get_callback = [this]() {
      return m_settings->unsafe_get_settings().wb_air_tx_channel_width;
    };
    ret.push_back(Setting{WB_CHANNEL_WIDTH, change_wb_channel_width});
    auto cb_change_video_fec_percentage = [this](std::string, int value) {
      return set_air_video_fec_percentage(value);
    };
    auto video_fec = openhd::IntSetting{effective_video_fec(),
                                       cb_change_video_fec_percentage};
    video_fec.get_callback = [this]() { return effective_video_fec(); };
    ret.push_back(Setting{WB_VIDEO_FEC_PERCENTAGE, video_fec});
    auto cb_enable_wb_video_variable_bitrate = [this](std::string, int value) {
      return set_air_enable_wb_video_variable_bitrate(value);
    };
    ret.push_back(Setting{
        WB_VIDEO_VARIABLE_BITRATE,
        openhd::IntSetting{(int)settings.enable_wb_video_variable_bitrate,
                           cb_enable_wb_video_variable_bitrate}});
    auto cb_wb_qp_max = [this](std::string, int value) {
      m_console->warn("qp_max value: {}", value);
      if (value < 0 || value > 51) {
        m_console->warn("Invalid wb_qp_max value: {}", value);
        return false;
      }
      m_settings->unsafe_get_settings().wb_qp_max = value;
      m_settings->persist();
      return true;
    };
    ret.push_back(Setting{
        WB_QP_MAX, openhd::IntSetting{(int)settings.wb_qp_max, cb_wb_qp_max}});

    auto cb_wb_qp_min = [this](std::string, int value) {
      m_console->warn("wb_qp_min value: {}", value);
      if (value < 0 || value > 51) {
        m_console->warn("Invalid wb_qp_min value: {}", value);
        return false;
      }
      m_settings->unsafe_get_settings().wb_qp_min = value;
      m_settings->persist();
      return true;
    };
    ret.push_back(Setting{
        WB_QP_MIN, openhd::IntSetting{(int)settings.wb_qp_min, cb_wb_qp_min}});

    auto cb_wb_max_fec_block_size_for_platform = [this](std::string,
                                                        int value) {
      return set_air_max_fec_block_size_for_platform(value);
    };
    ret.push_back(
        Setting{WB_MAX_FEC_BLOCK_SIZE_FOR_PLATFORM,
                openhd::IntSetting{(int)settings.wb_max_fec_block_size,
                                   cb_wb_max_fec_block_size_for_platform}});
    auto cb_wb_video_rate_for_mcs_adjustment_percent = [this](std::string,
                                                              int value) {
      return set_air_wb_video_rate_for_mcs_adjustment_percent(value);
    };
    ret.push_back(
        Setting{WB_VIDEO_RATE_FOR_MCS_ADJUSTMENT_PERC,
                openhd::IntSetting{
                    (int)settings.wb_video_rate_for_mcs_adjustment_percent,
                    cb_wb_video_rate_for_mcs_adjustment_percent}});
    // changing the mcs index via rc channel only makes sense on air,
    // and is only possible if the card supports it
    if (m_broadcast_cards.at(0).supports_openhd_wifibroadcast()) {
      auto cb_enable_rc_openhd_control = [this](std::string, int value) {
        if (!openhd::validate_yes_or_no(value)) return false;
        m_settings->unsafe_get_settings().wb_enable_rc_openhd_control = value;
        m_settings->persist();
        return true;
      };
      ret.push_back(Setting{
          openhd::WB_ENABLE_RC_OPENHD_CONTROL,
          openhd::IntSetting{
              (int)settings.wb_enable_rc_openhd_control,
              cb_enable_rc_openhd_control}});
      auto cb_rc_settings_base_channel = [this](std::string, int value) {
        if (value < 0 || value > 15) return false;
        m_settings->unsafe_get_settings().wb_rc_settings_base_channel = value;
        m_settings->persist();
        return true;
      };
      ret.push_back(Setting{
          openhd::WB_RC_SETTINGS_BASE_CHANNEL,
          openhd::IntSetting{settings.wb_rc_settings_base_channel,
                             cb_rc_settings_base_channel}});
      auto add_rc_ranges = [this, &ret, &settings](
          const char* id, rc::RangeKind kind, std::string WBLinkSettings::*profile) {
        auto update = [this, kind, profile](std::string, std::string value) {
          if (!rc::parse_ranges(value, kind)) return false;
          m_settings->set_rc_ranges(profile, std::move(value));
          return true;
        };
        ret.push_back(Setting{id, StringSetting{settings.*profile, update}});
      };
      add_rc_ranges("RC_TX_RANGES", rc::RangeKind::TxMode, &WBLinkSettings::wb_tx_mode_rc_ranges);
      add_rc_ranges("RC_FHSS_RANGES", rc::RangeKind::Fhss, &WBLinkSettings::wb_fhss_rc_ranges);
      auto cb_tx_mode_via_rc_channel = [this](std::string, int value) {
        if (value < 0 || value > 18) {
          return false;
        }
        m_settings->unsafe_get_settings().wb_tx_mode_via_rc_channel = value;
        m_settings->persist();
        if (value == openhd::WB_TX_MODE_VIA_RC_CHANNEL_OFF) {
          m_rc_tx_mode_override = -1;
          re_enable_injection_unless_user_passive_mode_enabled();
          m_request_apply_tx_power = true;
        }
        return true;
      };
      ret.push_back(Setting{
          openhd::WB_TX_MODE_VIA_RC_CHANNEL,
          openhd::IntSetting{(int)settings.wb_tx_mode_via_rc_channel,
                             cb_tx_mode_via_rc_channel}});
      auto cb_fhss_via_rc_channel = [this](std::string, int value) {
        if (value < 0 || value > 18) {
          return false;
        }
        m_settings->unsafe_get_settings().wb_fhss_via_rc_channel = value;
        m_settings->persist();
        return true;
      };
      ret.push_back(Setting{
          openhd::WB_FHSS_VIA_RC_CHANNEL,
          openhd::IntSetting{(int)settings.wb_fhss_via_rc_channel,
                             cb_fhss_via_rc_channel}});
    }
    auto cb_dev_air_set_high_retransmit_count = [this](std::string, int value) {
      return set_dev_air_set_high_retransmit_count(value);
    };
    ret.push_back(Setting{
        WB_DEV_AIR_SET_HIGH_RETRANSMIT_COUNT,
        openhd::IntSetting{(int)settings.wb_dev_air_set_high_retransmit_count,
                           cb_dev_air_set_high_retransmit_count}});
  }
    ret.push_back(Setting{"ESP_ANALYSE", openhd::IntSetting{(int)settings.wb_enable_esp_analyse,
        [this](std::string, int value) {
          if (!validate_yes_or_no(value)) return false;
          m_settings->unsafe_get_settings().wb_enable_esp_analyse = value;
          m_settings->persist();
          return true;
        }}});
  if (m_profile.is_ground()) {
    // We display the total n of detected RX cards such that users can validate
    // their multi rx setup(s) if there is more than one rx card detected (Note:
    // air always has exactly one monitor mode wi-fi card)
    const int n_rx_cards = static_cast<int>(m_broadcast_cards.size());
    if (n_rx_cards > 1) {
      ret.push_back(openhd::create_read_only_int("WB_N_RX_CARDS", n_rx_cards));
    }
    // feature on the ground station only
    auto cb_passive = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_enable_listen_only_mode = value;
      m_settings->persist();
      m_wb_txrx->set_passive_mode(value);
      return true;
    };
    ret.push_back(
        Setting{openhd::WB_PASSIVE_MODE,
                openhd::IntSetting{(int)settings.wb_enable_listen_only_mode,
                                   cb_passive}});
  }
  {
    auto cb_redundant = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      if (value && (m_settings->get_settings().wb_enable_adaptive_channel ||
                    m_settings->get_settings().wb_enable_fhss)) {
        m_console->warn(
            "Redundant TX cannot use the radio reserved as adaptive scout");
        return false;
      }
      m_settings->unsafe_get_settings().wb_enable_redundant_tx = value;
      m_settings->persist();
      m_wb_txrx->set_enable_redundant_tx(value);
      return true;
    };
    ret.push_back(
        Setting{openhd::WB_ENABLE_REDUNDANT_TX,
                openhd::IntSetting{(int)settings.wb_enable_redundant_tx,
                                   cb_redundant}});
  }
  if (adaptive_channel_supported()) {
    auto cb_adaptive_channel = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      if (value && m_settings->get_settings().wb_enable_fhss) return false;
      auto& mutable_settings = m_settings->unsafe_get_settings();
      mutable_settings.wb_enable_adaptive_channel = value != 0;
      if (value != 0) {
        // Card 1 is RX-only while it surveys channels away from the live link.
        mutable_settings.wb_enable_redundant_tx = false;
        m_wb_txrx->set_enable_redundant_tx(false);
      } else {
        const auto current = m_settings->snapshot();
        m_wb_txrx->set_devourer_card_channel(
            1, current.wb_frequency, current.wb_air_tx_channel_width);
      }
      m_settings->persist();
      reset_adaptive_channel_selection();
      m_console->info("Adaptive channel selection {}",
                      value != 0 ? "enabled" : "disabled");
      return true;
    };
    ret.push_back(Setting{
        openhd::WB_ENABLE_ADAPTIVE_CHANNEL,
        openhd::IntSetting{(int)settings.wb_enable_adaptive_channel,
                           cb_adaptive_channel}});
  }
  if (m_wb_txrx && m_wb_txrx->uses_devourer()) {
    auto cb_fhss = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      auto& mutable_settings = m_settings->unsafe_get_settings();
      mutable_settings.wb_enable_fhss = value != 0;
      if (value) {
        mutable_settings.wb_enable_adaptive_channel = false;
        mutable_settings.wb_enable_redundant_tx = false;
        m_wb_txrx->set_enable_redundant_tx(false);
        reset_adaptive_channel_selection();
      } else if (m_devourer_fhss_running) {
        m_wb_txrx->stop_devourer_fhss();
        m_devourer_fhss_running = false;
        const auto current = m_settings->snapshot();
        m_wb_txrx->set_devourer_channel(
            current.wb_frequency,
            m_profile.is_air
                ? static_cast<int>(current.wb_air_tx_channel_width)
                : m_gnd_curr_rx_channel_width.load());
      }
      m_settings->persist();
      return true;
    };
    ret.push_back(Setting{
        openhd::WB_ENABLE_FHSS,
        openhd::IntSetting{static_cast<int>(settings.wb_enable_fhss), cb_fhss}});

    auto cb_fhss_slot = [this](std::string, int value) {
      if (value != 25 && value != 50 && value != 100) return false;
      m_settings->unsafe_get_settings().wb_fhss_slot_ms = value;
      m_settings->persist();
      if (m_devourer_fhss_running) {
        m_wb_txrx->stop_devourer_fhss();
        m_devourer_fhss_running = false;
      }
      return true;
    };
    ret.push_back(Setting{
        openhd::WB_FHSS_SLOT_MS,
        openhd::IntSetting{settings.wb_fhss_slot_ms, cb_fhss_slot}});
  }
  {
    // Retransmission
    auto cb_retransmission = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_enable_retransmission = value;
      m_settings->persist();
      // Changing retransmission at runtime is complex as it requires
      // reconstructing WBStreamTx For now, we require a reboot for this to take
      // full effect, but we save the setting. Or we could trigger a restart of
      // video streams, but that's invasive. Let's assume reboot required or
      // user accepts it applies on next start.
      return true;
    };
    ret.push_back(
        Setting{openhd::WB_ENABLE_RETRANSMISSION,
                openhd::IntSetting{(int)settings.wb_enable_retransmission,
                                   cb_retransmission}});
  }
  if (m_profile.is_air) {
    ret.push_back(openhd::create_read_only_int("WB_REPAIR_CAP", 1));
    ret.push_back(openhd::create_read_only_int("WB_UART_CAP", 1));
    ret.push_back(openhd::create_read_only_int("WB_AUTO_CAP",
        !m_broadcast_cards.empty() && wifi_card_supports_variable_mcs(m_broadcast_cards.front())));
  } else {
    auto cb = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_fast_repair = value;
      m_settings->persist();
      if (!m_wb_video_rx_list.empty())
        m_wb_video_rx_list.front()->set_video_repair(value);
      return true;
    };
    auto cb_uart = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_uart_feedback = value;
      m_settings->persist();
      if (!m_wb_video_rx_list.empty())
        m_wb_video_rx_list.front()->set_uart_feedback(value);
      return true;
    };
    ret.push_back(Setting{"WB_UART_FB",
                          openhd::IntSetting{(int)settings.wb_uart_feedback, cb_uart}});
    auto cb_auto = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_auto_rate = value;
      m_settings->persist();
      if (!m_wb_video_rx_list.empty())
        m_wb_video_rx_list.front()->set_auto_rate(value);
      return true;
    };
    ret.push_back(Setting{"WB_AUTO_RATE",
                          openhd::IntSetting{(int)settings.wb_auto_rate, cb_auto}});
    ret.push_back(Setting{"WB_FAST_REPAIR",
                          openhd::IntSetting{(int)settings.wb_fast_repair, cb}});
  }
  {
    // Retransmission per packet type
    auto cb_retransmission_video = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_enable_retransmission_video = value;
      m_settings->persist();
      return true;
    };
    ret.push_back(
        Setting{openhd::WB_ENABLE_RETRANSMISSION_VIDEO,
                openhd::IntSetting{(int)settings.wb_enable_retransmission_video,
                                   cb_retransmission_video}});
  }
  {
    auto cb_retransmission_telemetry = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_enable_retransmission_telemetry =
          value;
      m_settings->persist();
      return true;
    };
    ret.push_back(Setting{
        openhd::WB_ENABLE_RETRANSMISSION_TELEMETRY,
        openhd::IntSetting{(int)settings.wb_enable_retransmission_telemetry,
                           cb_retransmission_telemetry}});
  }
  {
    auto cb_retransmission_rc = [this](std::string, int value) {
      if (!validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_enable_retransmission_rc = value;
      m_settings->persist();
      return true;
    };
    ret.push_back(
        Setting{openhd::WB_ENABLE_RETRANSMISSION_RC,
                openhd::IntSetting{(int)settings.wb_enable_retransmission_rc,
                                   cb_retransmission_rc}});
  }
  {
    auto cb_retransmission_history_video_ms = [this](std::string, int value) {
      if (value < WB_RETRANSMISSION_HISTORY_MIN_MS ||
          value > WB_RETRANSMISSION_HISTORY_MAX_MS) {
        return false;
      }
      m_settings->unsafe_get_settings().wb_retransmission_history_video_ms =
          value;
      m_settings->persist();
      const auto& curr_settings = m_settings->unsafe_get_settings();
      apply_retransmission_history_window(
          curr_settings.wb_retransmission_history_video_ms,
          curr_settings.wb_retransmission_history_telemetry_ms,
          curr_settings.wb_retransmission_history_rc_ms);
      return true;
    };
    ret.push_back(
        Setting{openhd::WB_RETRANSMISSION_HISTORY_VIDEO_MS,
                openhd::IntSetting{settings.wb_retransmission_history_video_ms,
                                   cb_retransmission_history_video_ms}});
  }
  {
    auto cb_retransmission_history_telemetry_ms = [this](std::string,
                                                         int value) {
      if (value < WB_RETRANSMISSION_HISTORY_MIN_MS ||
          value > WB_RETRANSMISSION_HISTORY_MAX_MS) {
        return false;
      }
      m_settings->unsafe_get_settings().wb_retransmission_history_telemetry_ms =
          value;
      m_settings->persist();
      const auto& curr_settings = m_settings->unsafe_get_settings();
      apply_retransmission_history_window(
          curr_settings.wb_retransmission_history_video_ms,
          curr_settings.wb_retransmission_history_telemetry_ms,
          curr_settings.wb_retransmission_history_rc_ms);
      return true;
    };
    ret.push_back(Setting{
        openhd::WB_RETRANSMISSION_HISTORY_TELEMETRY_MS,
        openhd::IntSetting{settings.wb_retransmission_history_telemetry_ms,
                           cb_retransmission_history_telemetry_ms}});
  }
  {
    auto cb_retransmission_history_rc_ms = [this](std::string, int value) {
      if (value < WB_RETRANSMISSION_HISTORY_MIN_MS ||
          value > WB_RETRANSMISSION_HISTORY_MAX_MS) {
        return false;
      }
      m_settings->unsafe_get_settings().wb_retransmission_history_rc_ms = value;
      m_settings->persist();
      const auto& curr_settings = m_settings->unsafe_get_settings();
      apply_retransmission_history_window(
          curr_settings.wb_retransmission_history_video_ms,
          curr_settings.wb_retransmission_history_telemetry_ms,
          curr_settings.wb_retransmission_history_rc_ms);
      return true;
    };
    ret.push_back(
        Setting{openhd::WB_RETRANSMISSION_HISTORY_RC_MS,
                openhd::IntSetting{settings.wb_retransmission_history_rc_ms,
                                   cb_retransmission_history_rc_ms}});
  }
  {
    auto cb_retransmission_request_retries = [this](std::string, int value) {
      if (value < 1 || value > 10) return false;
      m_settings->unsafe_get_settings().wb_retransmission_request_retries =
          value;
      m_settings->persist();
      if (m_wb_tele_rx) {
        m_wb_tele_rx->set_retransmission_request_retries(value);
      }
      for (auto& wb_rx : m_wb_video_rx_list) {
        if (wb_rx) {
          wb_rx->set_retransmission_request_retries(value);
        }
      }
      if (m_wb_audio_rx) {
        m_wb_audio_rx->set_retransmission_request_retries(value);
      }
      return true;
    };
    ret.push_back(
        Setting{openhd::WB_RETRANSMISSION_REQUEST_RETRIES,
                openhd::IntSetting{settings.wb_retransmission_request_retries,
                                   cb_retransmission_request_retries}});
  }
  const bool any_card_supports_stbc_ldpc_sgi =
      openhd::wb::any_card_supports_stbc_ldpc_sgi(m_broadcast_cards);
  // Expose HT coding controls for adapters whose backend supports them.
  if (any_card_supports_stbc_ldpc_sgi) {
    // STBC - definitely for advanced users, but aparently it can have benefits.
    auto cb_wb_enable_stbc = [this](std::string, int stbc) {
      if (!openhd::is_valid_stbc(stbc)) return false;
      m_settings->unsafe_get_settings().wb_enable_stbc = stbc;
      m_settings->persist();
      m_tx_header_1->update_stbc(stbc);
      if (!m_wb_txrx->uses_devourer()) {
        m_tx_header_2->update_stbc(stbc);
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        WB_ENABLE_STBC,
        openhd::IntSetting{settings.wb_enable_stbc, cb_wb_enable_stbc}});
    // These 2 params are exposed by default from OpenHD, but whitelisted in
    // QOpenHD to prevent inexperienced users from changing them
    auto cb_wb_enable_ldpc = [this](std::string, int ldpc) {
      if (!validate_yes_or_no(ldpc)) return false;
      m_settings->unsafe_get_settings().wb_enable_ldpc = ldpc;
      m_settings->persist();
      m_tx_header_1->update_ldpc(ldpc);
      if (!m_wb_txrx->uses_devourer()) {
        m_tx_header_2->update_ldpc(ldpc);
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        WB_ENABLE_LDPC,
        openhd::IntSetting{settings.wb_enable_ldpc, cb_wb_enable_ldpc}});
    auto cb_wb_enable_sg = [this](std::string, int short_gi) {
      if (!validate_yes_or_no(short_gi)) return false;
      m_settings->unsafe_get_settings().wb_enable_short_guard = short_gi;
      m_settings->persist();
      m_tx_header_1->update_guard_interval(short_gi);
      if (!m_wb_txrx->uses_devourer()) {
        m_tx_header_2->update_guard_interval(short_gi);
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        WB_ENABLE_SHORT_GUARD,
        openhd::IntSetting{settings.wb_enable_short_guard, cb_wb_enable_sg}});
  } else {
    // no-op
  }
  // One public TX-power control for every supported radio. The legacy raw
  // mW/index fields remain in persisted settings solely for migration and are
  // deliberately not exposed as MAVLink parameters.
  auto cb_wb_tx_power_level = [this](std::string, int value) {
    return request_set_tx_power_level(value);
  };
  ret.push_back(openhd::Setting{
      WB_TX_POWER_LEVEL,
      openhd::IntSetting{settings.wb_tx_power_level, cb_wb_tx_power_level}});

  // PIT mode limits the Air transmitter only. Ground always uses its own
  // selected power, including when an older settings file has PIT enabled.
  if (m_profile.is_air) {
    auto cb_wb_pit_mode = [this](std::string, int value) {
      if (!openhd::validate_yes_or_no(value)) return false;
      m_settings->unsafe_get_settings().wb_pit_mode = value;
      m_settings->persist();
      m_request_apply_tx_power = true;
      return true;
    };
    ret.push_back(openhd::Setting{
        WB_PIT_MODE, openhd::IntSetting{settings.wb_pit_mode, cb_wb_pit_mode}});
  }

  auto cb_wb_enable_devourer_logging = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_settings->unsafe_get_settings().wb_enable_devourer_logging = value;
    m_settings->persist();
    const bool enabled = value != 0 || openhd::log::persistent_logging_enabled();
    const auto path = enabled
                          ? openhd::log::prepare_devourer_log(
                                openhd::log::persistent_log_directory())
                          : std::string{};
    m_wb_txrx->set_devourer_log_path(path);
    return true;
  };
  ret.push_back(openhd::Setting{
      WB_ENABLE_DEVOURER_LOGS, openhd::IntSetting{settings.wb_enable_devourer_logging, cb_wb_enable_devourer_logging}});

  auto persist_udp_and_rebuild = [this](auto mutate) {
    mutate(m_settings->unsafe_get_settings());
    m_settings->persist();
    rebuild_udp_data_stream();
    return true;
  };
  ret.push_back(openhd::Setting{
      WB_UDP_DATA_ENABLE,
      openhd::IntSetting{settings.wb_udp_data_enabled, [=](std::string, int v) {
        if (!openhd::validate_yes_or_no(v)) return false;
        return persist_udp_and_rebuild(
            [v](auto& s) { s.wb_udp_data_enabled = v != 0; });
      }}});
  auto udp_port_setting = [&](const char* id, int current, bool input) {
    ret.push_back(openhd::Setting{
        id, openhd::IntSetting{current, [=](std::string, int v) {
          if (v < 1024 || v > 65535) return false;
          return persist_udp_and_rebuild([=](auto& s) {
            if (input)
              s.wb_udp_data_input_port = v;
            else
              s.wb_udp_data_output_port = v;
          });
        }}});
  };
  udp_port_setting(WB_UDP_DATA_IN_PORT, settings.wb_udp_data_input_port, true);
  udp_port_setting(WB_UDP_DATA_OUT_PORT, settings.wb_udp_data_output_port,
                   false);
  ret.push_back(openhd::Setting{
      WB_UDP_DATA_FEC,
      openhd::IntSetting{settings.wb_udp_data_fec_percentage,
                         [=](std::string, int v) {
        if (v < 0 || v > 100) return false;
        return persist_udp_and_rebuild(
            [v](auto& s) { s.wb_udp_data_fec_percentage = v; });
      }}});
  ret.push_back(openhd::Setting{
      WB_UDP_DATA_BUDGET,
      openhd::IntSetting{settings.wb_udp_data_link_budget_percent,
                         [=](std::string, int v) {
        if (v < 1 || v > 80) return false;
        return persist_udp_and_rebuild(
            [v](auto& s) { s.wb_udp_data_link_budget_percent = v; });
      }}});
  ret.push_back(openhd::Setting{
      WB_UDP_DATA_MAX_KBPS,
      openhd::IntSetting{settings.wb_udp_data_max_bitrate_kbits,
                         [=](std::string, int v) {
        if (v < 0 || v > 100000) return false;
        return persist_udp_and_rebuild(
            [v](auto& s) { s.wb_udp_data_max_bitrate_kbits = v; });
      }}});

  for (auto& setting:ret) {
    setting.seed_allowed=m_settings->created_defaults();
    if (setting.id==WB_FREQUENCY) setting.metadata=[this] {
      auto choices=nlohmann::json::array();
      const auto& state=m_settings->get_settings();
      const int width=m_profile.is_air ? state.wb_air_tx_channel_width :
        (m_management_gnd && m_management_gnd->m_air_reported_curr_channel_width>0 ?
         m_management_gnd->m_air_reported_curr_channel_width.load() : m_gnd_curr_rx_channel_width.load());
      if (!m_broadcast_cards.empty()) for (const auto frequency:m_broadcast_cards.front().get_supported_frequencies_2G_5G()) {
        const bool supported=std::all_of(m_broadcast_cards.begin(),m_broadcast_cards.end(),[&](const auto& card){
          return wifi_card_supports_frequency_channel_width(card,frequency,width);
        });
        if (supported) choices.push_back({{"value",frequency},{"label",std::to_string(frequency)+" MHz"}});
      }
      return nlohmann::json{{"choices",choices},{"writable",!state.wb_enable_fhss},
        {"reason",state.wb_enable_fhss ? "Disable FHSS to change the fixed frequency" : ""},
        {"enforce",!openhd::wb::disable_all_frequency_checks()}};
    };
    if (setting.id==WB_CHANNEL_WIDTH) setting.metadata=[this] {
      auto choices=nlohmann::json::array();
      const int frequency=m_settings->get_settings().wb_frequency;
      for (int width:{10,20,40}) {
        const bool supported=!m_broadcast_cards.empty() && std::all_of(m_broadcast_cards.begin(),m_broadcast_cards.end(),[&](const auto& card){
          return (width!=40 || wifi_card_supports_40Mhz_channel_width_injection(card)) &&
              wifi_card_supports_frequency_channel_width(card,frequency,width);
        });
        if (supported) choices.push_back({{"value",width},{"label",std::to_string(width)+" MHz"}});
      }
      const bool fhss=m_settings->get_settings().wb_enable_fhss;
      return nlohmann::json{{"choices",choices},{"writable",!fhss},{"reason",fhss ? "Disable FHSS to change channel width" : ""},{"enforce",true}};
    };
    if (setting.id==WB_MCS_INDEX) setting.metadata=[this] {
      const bool variable=!m_broadcast_cards.empty() && wifi_card_supports_variable_mcs(m_broadcast_cards.front());
      return nlohmann::json{{"available",m_profile.is_ground() || variable},{"writable",variable},
        {"reason",variable ? "" : "This radio uses a fixed MCS rate"}};
    };
  }
  if (m_profile.is_air) {
    OHDUtil::vec_append(ret, m_settings->get_rc_profile_settings(
        [this]() { m_pending_rc_channel_width = 0; }));
  }
  openhd::validate_provided_ids(ret);
  return ret;
}
#pragma clang diagnostic pop

void WBLink::loop_do_work() {
  m_gnd_last_valid_rx = std::chrono::steady_clock::now();
  while (m_work_thread_run) {
    // Perform any queued up work if it exists
    {
      m_work_item_queue_mutex.lock();
      if (!m_work_item_queue.empty()) {
        auto front = m_work_item_queue.front();
        if (front->ready_to_be_executed()) {
          m_console->debug("Start execute work item {}", front->TAG);
          front->execute();
          m_console->debug("Done executing work item {}", front->TAG);
          m_work_item_queue.pop();
        }
      }
      m_work_item_queue_mutex.unlock();
    }
    // If needed, apply the proper tx power (depending on armed / disarmed
    // state).
    bool tmp_true = true;
    if (m_request_apply_tx_power.compare_exchange_strong(tmp_true, false)) {
      apply_txpower();
    }
    wt_perform_mcs_via_rc_channel_if_enabled();
    wt_perform_rc_settings_protocol_if_enabled();
    wt_perform_bw_via_rc_channel_if_enabled();
    wt_perform_tx_mode_via_rc_channel_if_enabled();
    wt_perform_fhss_via_rc_channel_if_enabled();
    wt_air_perform_frequency_retry();
    wt_manage_devourer_fhss();
    wt_air_check_adaptive_channel_switch();
    wt_air_perform_adaptive_channel_selection();
    wt_gnd_perform_channel_management();
    // air_perform_reset_frequency();
    // Perform thermal protection level calculation before rate adjustment !
    wt_perform_update_thermal_protection();
    wt_auto_rate();
    wt_perform_rate_adjustment();
    //  After we've applied the rate, we update the tx header mcs index if
    //  necessary
    tmp_true = true;
    if (m_request_apply_tx_mcs_index.compare_exchange_strong(tmp_true, false)) {
      const int mcs_index = get_configured_tx_mcs_index();
      m_tx_header_1->update_mcs_index(mcs_index);
      if (!m_wb_txrx->uses_devourer()) {
        // Keep width announcements and session packets decodable during
        // a fade, even when the last video profile was aggressive.
        m_tx_header_2->update_mcs_index(
            m_profile.is_air && m_auto_mcs.load() >= 0 ? 0 : mcs_index);
      }
    }
    // update statistics in regular intervals
    wt_update_statistics();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

void WBLink::wt_update_statistics() {
  const auto elapsed_since_last =
      std::chrono::steady_clock::now() - m_last_stats_recalculation;
  if (elapsed_since_last < RECALCULATE_STATISTICS_INTERVAL) {
    return;
  }
  m_last_stats_recalculation = std::chrono::steady_clock::now();
  const auto& curr_settings = m_settings->unsafe_get_settings();
  const int rc_tx_mode_override = m_rc_tx_mode_override.load();
  const bool rc_tx_mode_pit =
      m_profile.is_air && rc_tx_mode_override ==
      static_cast<int>(openhd::wb::RCChannelHelper::TxMode::PIT);
  apply_retransmission_history_window(
      curr_settings.wb_retransmission_history_video_ms,
      curr_settings.wb_retransmission_history_telemetry_ms,
      curr_settings.wb_retransmission_history_rc_ms);
  const bool use_power_levels =
      is_valid_power_level(curr_settings.wb_tx_power_level);
  const auto sysutil_profiles =
      use_power_levels ? load_sysutil_power_profiles()
                       : std::unordered_map<std::string, SysutilPowerProfile>{};
  auto get_effective_power = [&](const WiFiCard& card, int card_idx,
                                 bool armed) {
    uint32_t power_mw = curr_settings.wb_tx_power_mw_per_card.at(card_idx);
    uint32_t power_idx = curr_settings.wb_tx_power_idx_per_card.at(card_idx);
    if (armed) {
      if (curr_settings.wb_tx_power_mw_armed_per_card.at(card_idx) !=
          openhd::WIFI_TX_POWER_MILLI_WATT_ARMED_DISABLED) {
        power_mw = curr_settings.wb_tx_power_mw_armed_per_card.at(card_idx);
      }
      if (curr_settings.wb_tx_power_idx_armed_per_card.at(card_idx) !=
          openhd::RTL8812AU_TX_POWER_INDEX_ARMED_DISABLED) {
        power_idx = curr_settings.wb_tx_power_idx_armed_per_card.at(card_idx);
      }
    }
    if (rc_tx_mode_pit && !use_power_levels) {
      power_mw = 10;
      power_idx = 0;
    }
    if (use_power_levels) {
      auto it = sysutil_profiles.find(card.device_name);
      if (it != sysutil_profiles.end()) {
        const auto& profile = it->second;
        const auto mode = resolve_power_mode(profile, card);
        if (mode != "FIXED") {
          bool use_index = (mode == "INDEX" || mode == "POWERINDEX");
          if (use_index && !card_uses_tx_power_index(card)) {
            use_index = false;
          }
          const bool pit_active = rc_tx_mode_pit ||
              (m_profile.is_air && rc_tx_mode_override < 0 && curr_settings.wb_pit_mode && !armed);
          const int level = openhd::effective_tx_power_level(
              m_profile.is_air, curr_settings.wb_tx_power_level, pit_active,
              m_wb_txrx->uses_devourer(), curr_settings.wb_air_tx_channel_width);
          const int value = power_level_to_value(profile, level);
          if (is_valid_power_value(value, use_index)) {
            if (use_index) {
              power_idx = static_cast<uint32_t>(value);
            } else {
              power_mw = static_cast<uint32_t>(value);
            }
          }
        }
      }
    }
    return std::pair<uint32_t, uint32_t>{power_mw, power_idx};
  };
  // telemetry is available on both air and ground
  openhd::link_statistics::StatsAirGround stats{};
  if (m_wb_tele_tx) {
    const auto curr_tx_stats = m_wb_tele_tx->get_latest_stats();
    const auto curr_rx_stats = m_wb_tele_rx->get_latest_stats();
    stats.telemetry.curr_tx_bps =
        curr_tx_stats.current_provided_bits_per_second;
    stats.telemetry.curr_tx_pps =
        curr_tx_stats.current_injected_packets_per_second;
    stats.telemetry.curr_rx_bps = curr_rx_stats.curr_in_bits_per_second;
    stats.telemetry.curr_rx_pps = curr_rx_stats.curr_in_packets_per_second;
  }
  if (m_profile.is_air) {
    // video on air
    for (int i = 0; i < m_wb_video_tx_list.size(); i++) {
      auto& wb_tx = *m_wb_video_tx_list.at(i);
      // auto& air_video=i==0 ? stats.air_video0 : stats.air_video1;
      const auto curr_tx_stats = wb_tx.get_latest_stats();
      // optimization - only send for active video links
      if (curr_tx_stats.n_injected_packets == 0) continue;
      openhd::link_statistics::Xmavlink_openhd_stats_wb_video_air_t air_video{};
      openhd::link_statistics::
          Xmavlink_openhd_stats_wb_video_air_fec_performance_t air_fec{};
      air_video.link_index = i;
      auto cam_stats = openhd::LinkActionHandler::instance().get_cam_info(i);
      const int rec_bitrate =
          cam_stats.target_bitrate_kbits > 0 ? cam_stats.target_bitrate_kbits
                                             : cam_stats.encoding_bitrate_kbits;
      air_video.curr_recommended_bitrate = clamp_to_int16(rec_bitrate);
      if (cam_stats.measured_bitrate_bps > 0) {
        air_video.curr_measured_encoder_bitrate = static_cast<int32_t>(
            std::min<uint32_t>(cam_stats.measured_bitrate_bps,
                               static_cast<uint32_t>(
                                   std::numeric_limits<int32_t>::max())));
      } else {
        air_video.curr_measured_encoder_bitrate = 0;
      }
      air_video.curr_injected_bitrate =
          curr_tx_stats.current_injected_bits_per_second;
      air_video.curr_injected_pps =
          curr_tx_stats.current_injected_packets_per_second;
      const int tx_dropped_frames =
          i == 0 ? m_primary_total_dropped_frames.load()
                 : m_secondary_total_dropped_frames.load();
      // const int tx_dropped_frames = curr_tx_stats.n_dropped_frames;
      air_video.curr_dropped_frames = tx_dropped_frames;
      air_video.dummy0 =
          (int8_t)m_thermal_protection_level.load(std::memory_order_relaxed);
      air_video.dummy1 = 776;
      air_video.dummy2 = static_cast<int32_t>(std::min<int64_t>(
          curr_tx_stats.current_provided_bits_per_second,
          std::numeric_limits<int32_t>::max()));
      const auto curr_tx_fec_stats = wb_tx.get_latest_fec_stats();
      air_fec.curr_fec_encode_time_avg_us =
          openhd::util::get_micros(curr_tx_fec_stats.curr_fec_encode_time.avg);
      air_fec.curr_fec_encode_time_min_us =
          openhd::util::get_micros(curr_tx_fec_stats.curr_fec_encode_time.min);
      air_fec.curr_fec_encode_time_max_us =
          openhd::util::get_micros(curr_tx_fec_stats.curr_fec_encode_time.max);
      air_fec.curr_fec_block_size_min =
          curr_tx_fec_stats.curr_fec_block_length.min;
      air_fec.curr_fec_block_size_max =
          curr_tx_fec_stats.curr_fec_block_length.max;
      air_fec.curr_fec_block_size_avg =
          curr_tx_fec_stats.curr_fec_block_length.avg;
      air_fec.curr_tx_delay_min_us = curr_tx_stats.curr_block_until_tx_min_us;
      air_fec.curr_tx_delay_max_us = curr_tx_stats.curr_block_until_tx_max_us;
      air_fec.curr_tx_delay_avg_us = curr_tx_stats.curr_block_until_tx_avg_us;
      air_video.curr_fec_percentage = effective_video_fec();
      stats.stats_wb_video_air.push_back(air_video);
      if (i == 0) {
        if (m_auto_mcs.load() >= 0) {
          // Smart Link v1. Report the actual allocation constraint, even
          // when a latent TX cap exceeds the camera's share of the pool.
          const auto allocation = openhd::bandwidth::Store::instance().read(
              openhd::bandwidth::Transport::WiFiBroadcast);
          const auto& primary = allocation.streams[0];
          enum Limit { Unknown, Link, Queue, Encoder, Shared, Fixed };
          const Limit limit = !allocation.available || !primary.active ? Unknown
                            : !primary.controllable ? Fixed
                            : primary.queue_limited ? Queue
                            : primary.encoder_limited ? Encoder
                            : allocation.streams[1].active || allocation.fixed_kbits > 0
                                ? Shared : Link;
          air_fec.dummy0 = 1;
          air_fec.dummy1 = (limit << 8) | static_cast<int>(m_auto_rate.status());
          air_fec.dummy2 = m_max_video_rate_for_current_wifi_fec_config.load();
        }
        stats.air_fec_performance = air_fec;
      }
    }
  } else {
    // video on ground
    for (int i = 0; i < m_wb_video_rx_list.size(); i++) {
      auto& wb_rx = *m_wb_video_rx_list.at(i);
      const auto wb_rx_stats = wb_rx.get_latest_stats();
      openhd::link_statistics::Xmavlink_openhd_stats_wb_video_ground_t
          ground_video{};
      openhd::link_statistics::
          Xmavlink_openhd_stats_wb_video_ground_fec_performance_t gnd_fec{};
      ground_video.link_index = i;
      // Use outgoing bitrate - otherwise, we get N times the bandwidth with
      // multiple RX-es.
      // ground_video.curr_incoming_bitrate=wb_rx_stats.curr_in_bits_per_second;
      ground_video.curr_incoming_bitrate = wb_rx_stats.curr_out_bits_per_second;
      const auto fec_stats = wb_rx.get_latest_fec_stats();
      ground_video.count_fragments_recovered =
          fec_stats.count_fragments_recovered;
      ground_video.count_blocks_recovered = fec_stats.count_blocks_recovered;
      ground_video.count_blocks_lost = fec_stats.count_blocks_lost;
      ground_video.count_blocks_total = fec_stats.count_blocks_total;
      ground_video.dummy2 = wb_rx_stats.curr_missing_packets_per_second;
      ground_video.dummy1 =
          clamp_to_int16(wb_rx_stats.curr_retransmission_requests_per_second);
      ground_video.dummy0 =
          clamp_to_int8(wb_rx_stats.curr_retransmission_packets_per_second);
      // Ground FEC v1 carries rolling packet counters in the unused fields.
      // Keep VIDEO_GROUND rates intact for older tethered clients. Both
      // counters wrap at 32768, far above one second of repair traffic.
      if (i == 0) {
        gnd_fec.dummy0 = 1;
        gnd_fec.dummy2 = wb_rx_stats.n_requested_packets & 0x7fff;
        gnd_fec.dummy1 = wb_rx_stats.n_retransmitted_packets_received & 0x7fff;
      }
      gnd_fec.curr_fec_decode_time_avg_us =
          openhd::util::get_micros(fec_stats.curr_fec_decode_time.avg);
      gnd_fec.curr_fec_decode_time_min_us =
          openhd::util::get_micros(fec_stats.curr_fec_decode_time.min);
      gnd_fec.curr_fec_decode_time_max_us =
          openhd::util::get_micros(fec_stats.curr_fec_decode_time.max);
      // TODO otimization: Only send stats for an active link
      stats.stats_wb_video_ground.push_back(ground_video);
      if (i == 0) stats.gnd_fec_performance = gnd_fec;
    }
  }
  const auto rxStats = m_wb_txrx->get_rx_stats();
  if (m_profile.is_air && !m_wb_video_tx_list.empty())
    m_wb_video_tx_list.front()->update_uplink_loss(rxStats.curr_lowest_packet_loss);
  const auto txStats = m_wb_txrx->get_tx_stats();
  stats.monitor_mode_link.curr_rx_packet_loss_perc =
      rxStats.curr_lowest_packet_loss;
  stats.monitor_mode_link.count_tx_inj_error_hint =
      txStats.count_tx_injections_error_hint;
  stats.monitor_mode_link.count_tx_dropped_packets =
      txStats.count_tx_dropped_packets;
  stats.monitor_mode_link.curr_tx_mcs_index = get_configured_tx_mcs_index();
  // m_console->debug("Big gaps:{}",rxStats.curr_big_gaps_counter);
  stats.monitor_mode_link.curr_tx_channel_mhz = curr_settings.wb_frequency;
  if (m_profile.is_air) {
    stats.monitor_mode_link.curr_tx_channel_w_mhz =
        curr_settings.wb_air_tx_channel_width;
  } else {
    stats.monitor_mode_link.curr_tx_channel_w_mhz = m_gnd_curr_rx_channel_width;
  }
  stats.monitor_mode_link.curr_rate_kbits =
      m_max_total_rate_for_current_wifi_config_kbits;
  stats.monitor_mode_link.curr_n_rate_adjustments = m_curr_n_rate_adjustments;
  stats.monitor_mode_link.curr_tx_pps = txStats.curr_packets_per_second;
  stats.monitor_mode_link.curr_tx_bps =
      txStats.curr_bits_per_second_excluding_overhead;
  stats.monitor_mode_link.curr_rx_pps = rxStats.curr_packets_per_second;
  stats.monitor_mode_link.curr_rx_bps = rxStats.curr_bits_per_second;
  stats.monitor_mode_link.pollution_perc = rxStats.curr_link_pollution_perc;
  stats.monitor_mode_link.dummy1 =
      static_cast<int16_t>(rxStats.curr_n_foreign_packets_pps);
  const int tmp_last_management_packet_ts =
      m_profile.is_air ? m_management_air->get_last_received_packet_ts_ms()
                       : m_management_gnd->get_last_received_packet_ts_ms();
  const int last_received_packet_ts = std::max(
      m_last_received_packet_ts_ms.load(), tmp_last_management_packet_ts);
  const auto elapsed_since_last_rx_packet_ms =
      openhd::util::steady_clock_time_epoch_ms() - last_received_packet_ts;
  const bool curr_rx_last_packet_status_good =
      elapsed_since_last_rx_packet_ms <= 5 * 1000;
  const auto bitfield = openhd::link_statistics::MonitorModeLinkBitfield{
      m_tx_header_1->thread_safe_get().stbc_enabled(),
      (bool)curr_settings.wb_enable_ldpc,
      (bool)curr_settings.wb_enable_short_guard,
      (bool)curr_rx_last_packet_status_good};
  stats.monitor_mode_link.bitfield =
      openhd::link_statistics::write_monitor_link_bitfield(bitfield);
  {
    // Operating mode
    stats.gnd_operating_mode.operating_mode = 0;
    stats.gnd_operating_mode.tx_passive_mode_is_enabled =
        curr_settings.wb_enable_listen_only_mode ? 1 : 0;
    stats.gnd_operating_mode.progress = 0;
  }
  // m_console->debug("{}",WBTxRx::tx_stats_to_string(txStats));
  // m_console->debug("{}",WBTxRx::rx_stats_to_string(rxStats));
  // m_console->debug("Pollution: {}",rxStats.curr_link_pollution_perc);
  assert(stats.cards.size() >= 4);
  // only populate actually used cards
  assert(m_broadcast_cards.size() <= stats.cards.size());
  const auto curr_active_tx = m_wb_txrx->get_curr_active_tx_card_idx();
  for (int i = 0; i < m_broadcast_cards.size(); i++) {
    const auto& card = m_broadcast_cards.at(i);
    auto& card_stats = stats.cards.at(i);
    card_stats.NON_MAVLINK_CARD_ACTIVE = true;
    auto rxStatsCard = m_wb_txrx->get_rx_stats_for_card(i);
    auto rf_rx_stats = m_wb_txrx->get_rx_rf_stats_for_card(i);
    if (card.devourer_wb_enabled ||
        m_broadcast_cards[i].type == WiFiCardType::OPENHD_RTL_88X2AU ||
        m_broadcast_cards[i].type == WiFiCardType::OPENHD_RTL_88X2BU ||
        m_broadcast_cards[i].type == WiFiCardType::OPENHD_RTL_88X2CU ||
        m_broadcast_cards[i].type == WiFiCardType::OPENHD_RTL_88X2EU ||
        m_broadcast_cards[i].type == WiFiCardType::OPENHD_RTL_8852BU) {
      // Value per adapter is shit, use the max of antenna(s) instead
      rf_rx_stats.adapter.rssi_dbm = std::max(rf_rx_stats.antenna1.rssi_dbm,
                                              rf_rx_stats.antenna2.rssi_dbm);
    }
    card_stats.tx_active = i == curr_active_tx ? 1 : 0;
    card_stats.rx_rssi = rf_rx_stats.adapter.rssi_dbm;
    card_stats.rx_signal_quality_adapter =
        rf_rx_stats.adapter.card_signal_quality_perc;
    card_stats.rx_noise_adapter = rf_rx_stats.adapter.noise_dbm;
    card_stats.rx_rssi_1 = rf_rx_stats.antenna1.rssi_dbm;
    card_stats.rx_rssi_2 = rf_rx_stats.antenna2.rssi_dbm;
    card_stats.rx_noise_antenna1 = rf_rx_stats.antenna1.noise_dbm;
    card_stats.rx_noise_antenna2 = rf_rx_stats.antenna2.noise_dbm;
    card_stats.rx_signal_quality_antenna1 =
        rf_rx_stats.antenna1.card_signal_quality_perc;
    card_stats.rx_signal_quality_antenna2 =
        rf_rx_stats.antenna2.card_signal_quality_perc;
    card_stats.rx_snr_antenna1 = -128;
    card_stats.rx_snr_antenna2 = -128;
    card_stats.card_temperature = -128;
    card_stats.dummy0 = -128;
    card_stats.dummy1 = 0;
    card_stats.dummy2 = static_cast<uint8_t>(card.sub_type);
    if (m_wb_txrx->uses_devourer()) {
      uint32_t metadata = static_cast<uint8_t>(card.sub_type);
      if (const auto thermal = m_wb_txrx->get_devourer_thermal_status(i)) {
        card_stats.card_temperature = static_cast<int8_t>(thermal->raw);
        const uint16_t packed_thermal =
            static_cast<uint16_t>(thermal->baseline) |
            (static_cast<uint16_t>(static_cast<uint8_t>(thermal->delta)) << 8);
        card_stats.dummy1 = static_cast<int16_t>(packed_thermal);
        if (thermal->valid) metadata |= DEVOURER_META_THERMAL_VALID;
      }
      if (const auto quality = m_wb_txrx->get_devourer_quality_snapshot(i)) {
        if (quality->quality_valid) {
          metadata |= DEVOURER_META_QUALITY_VALID;
          metadata |= (static_cast<uint32_t>(quality->verdict) & 0x7u)
                      << DEVOURER_META_VERDICT_SHIFT;
          card_stats.rx_rssi = clamp_i8(quality->rssi_mean_dbm);
        }
        if (quality->paths_valid) {
          metadata |= DEVOURER_META_PATHS_VALID;
          metadata |= (static_cast<uint32_t>(quality->active_mask) & 0xfu)
                      << DEVOURER_META_ACTIVE_MASK_SHIFT;
          metadata |= (static_cast<uint32_t>(quality->n_active) & 0x7u)
                      << DEVOURER_META_ACTIVE_COUNT_SHIFT;
          if (quality->path_rssi_valid[0])
            card_stats.rx_rssi_1 = clamp_i8(quality->path_rssi_dbm[0]);
          if (quality->path_rssi_valid[1])
            card_stats.rx_rssi_2 = clamp_i8(quality->path_rssi_dbm[1]);
          if (quality->path_snr_valid[0])
            card_stats.rx_snr_antenna1 = clamp_i8(quality->path_snr_db[0]);
          if (quality->path_snr_valid[1])
            card_stats.rx_snr_antenna2 = clamp_i8(quality->path_snr_db[1]);
          if (quality->path_rssi_valid[0] && quality->path_snr_valid[0])
            card_stats.rx_noise_antenna1 = clamp_i8(
                quality->path_rssi_dbm[0] - quality->path_snr_db[0]);
          if (quality->path_rssi_valid[1] && quality->path_snr_valid[1])
            card_stats.rx_noise_antenna2 = clamp_i8(
                quality->path_rssi_dbm[1] - quality->path_snr_db[1]);
        }
        if (quality->noise_floor_valid) {
          metadata |= DEVOURER_META_NOISE_VALID;
          card_stats.rx_noise_adapter = clamp_i8(quality->noise_floor_dbm);
        } else if (quality->absolute_noise_floor_valid) {
          metadata |= DEVOURER_META_NOISE_VALID | DEVOURER_META_ABS_NOISE;
          card_stats.rx_noise_adapter =
              clamp_i8(quality->absolute_noise_floor_dbm);
        }
        if (quality->evm_valid) {
          metadata |= DEVOURER_META_EVM_VALID;
          card_stats.dummy0 = clamp_i8(quality->evm_mean_db);
        }
      }
      card_stats.dummy2 = static_cast<int32_t>(metadata);
    } else {
      const auto proc_base_opt =
          resolve_proc_base_dir(card.driver_name, card.device_name);
      if (proc_base_opt.has_value()) {
        const auto& proc_base = proc_base_opt.value();
        if (const auto temp_opt = read_proc_temperature(proc_base);
            temp_opt.has_value()) {
          card_stats.card_temperature = static_cast<int8_t>(temp_opt.value());
        }
        if (const auto snr_a_opt = read_proc_int(proc_base, "snr_a");
            snr_a_opt.has_value()) {
          card_stats.rx_snr_antenna1 = static_cast<int8_t>(snr_a_opt.value());
        }
        if (const auto snr_b_opt = read_proc_int(proc_base, "snr_b");
            snr_b_opt.has_value()) {
          card_stats.rx_snr_antenna2 = static_cast<int8_t>(snr_b_opt.value());
        }
      }
    }
    // Driver SNR is only a fallback on cards without per-packet noise.
    // Never use the USB-wide survey as a video stream measurement.
    if (m_profile.is_ground() && !m_wb_txrx->uses_devourer() &&
        !m_wb_video_rx_list.empty()) {
      m_wb_video_rx_list.front()->set_card_snr(
          i, std::max(card_stats.rx_snr_antenna1, card_stats.rx_snr_antenna2));
    }
    card_stats.count_p_received = rxStatsCard.count_p_valid;
    card_stats.count_p_injected = 0;
    card_stats.curr_rx_packet_loss_perc = rxStatsCard.curr_packet_loss;
    card_stats.tx_power_current = card_uses_tx_power_index(card)
                                      ? m_curr_tx_power_idx.load()
                                      : m_curr_tx_power_mw.load();
    const auto disarmed_power = get_effective_power(card, i, false);
    const auto armed_power = get_effective_power(card, i, true);
    card_stats.tx_power_disarmed = card_uses_tx_power_index(card)
                                       ? disarmed_power.second
                                       : disarmed_power.first;
    card_stats.tx_power_armed = card_uses_tx_power_index(card)
                                    ? armed_power.second
                                    : armed_power.first;
    card_stats.curr_status = m_wb_txrx->get_card_has_disconnected(i) ? 1 : 0;
    card_stats.card_type = wifi_card_type_to_int(card.type);
    card_stats.card_sub_type = card.sub_type;
    // m_console->debug("Signal quality {}",card_stats.signal_quality);
  }
  stats.is_air = m_profile.is_air;
  stats.ready = true;
  openhd::LinkActionHandler::instance().update_link_stats(stats);
  if (m_profile.is_ground()) {
    if (rxStats.likely_mismatching_encryption_key) {
      const auto elapsed =
          std::chrono::steady_clock::now() - m_last_log_key_mismatch;
      if (elapsed > std::chrono::seconds(3)) {
        m_console->warn("Keypair mismatch");
        m_last_log_key_mismatch = std::chrono::steady_clock::now();
      }
    }
  }
  {
    const auto settings = m_settings->snapshot();
    apply_retransmission_history_window(
        settings.wb_retransmission_history_video_ms,
        settings.wb_retransmission_history_telemetry_ms,
        settings.wb_retransmission_history_rc_ms);
  }
  // m_console->debug("Last received packet mcs:{}
  // chan_width:{}",rxStats.last_received_packet_mcs_index,rxStats.last_received_packet_channel_width);
}

int WBLink::effective_video_fec() const {
  const int fec = m_auto_fec.load();
  return fec >= 0 ? fec : static_cast<int>(m_settings->get_settings().wb_video_fec_percentage);
}

void WBLink::wt_auto_rate() {
  using namespace std::chrono_literals;
  if (!m_profile.is_air || !m_radio_available || m_wb_video_tx_list.empty() ||
      m_broadcast_cards.empty() || !m_management_air) return;
  const auto q = m_wb_video_tx_list.front()->video_quality();
  const auto now = std::chrono::steady_clock::now();
  const auto& s = m_settings->get_settings();
  const int width = s.wb_air_tx_channel_width;
  const bool rc_width = m_settings->get_rc_channel(
      &openhd::WBLinkSettings::wb_bw_via_rc_channel) > 0;
  const bool blocked = rc_width || s.wb_enable_fhss ||
      s.wb_enable_adaptive_channel || m_settings->get_rc_channel(
          &openhd::WBLinkSettings::wb_mcs_index_via_rc_channel) > 0;
  using Mode = openhd::wb::AutoRate::Mode;
  const bool eligible = !blocked && (width == 20 || width == 40) &&
      openhd::LinkActionHandler::instance().video_auto_bitrate_enabled() &&
      wifi_card_supports_variable_mcs(m_broadcast_cards.front());
  const auto mode = m_auto_rate.mode(now, q.received, eligible, q.manual);
  const bool active = mode != Mode::Manual;
  const auto samples = m_queue_meter.take();
  const int newly_dropped = m_auto_pending_drops.exchange(0);
  int next_mcs = -1;
  int next_width = width;
  if (mode == Mode::Fallback) {
    next_mcs = openhd::wb::AutoRate::fallback.mcs;
    next_width = openhd::wb::AutoRate::fallback.width;
  } else if (active) {
    const auto camera = openhd::LinkActionHandler::instance().get_cam_info(0);
    auto& queue = m_auto_rate.queue;
    const int previous_cap = queue.cap_kbits();
    queue.observe(now, newly_dropped, camera.target_bitrate_kbits, samples,
                  now - q.received <= 350ms && q.expected >= 20 &&
                  q.missing * 100u <= q.expected && now >= q.burst_until);
    if (queue.cap_kbits() != previous_cap)
      m_console->debug("SmartLink TX queue cap {} -> {} kbit/s, backlog {}/{} "
                       "pictures, {} drops, camera target {} kbit/s",
                       previous_cap, queue.cap_kbits(), samples.depth_sum,
                       samples.pictures, newly_dropped, camera.target_bitrate_kbits);
    const bool wide = width == 20 && q.wide &&
        wifi_card_supports_40Mhz_channel_width_injection(m_broadcast_cards.front()) &&
        openhd::wb::all_cards_support_frequency_and_channel_width(
            s.wb_frequency, 40, m_broadcast_cards, nullptr);
    const auto target = m_auto_rate.update(
        now, q.received, q.expected, q.missing, get_configured_tx_mcs_index(),
        width, wide, newly_dropped > 0 || queue.congested(),
        now < q.burst_until, q.signal.rssi,
        q.signal.snr);
    next_mcs = target.mcs;
    next_width = target.width;
  } else {
    if (!blocked && s.wb_manual_width && now >= m_auto_next_restore) {
      next_width = s.wb_manual_width;
      m_auto_next_restore = now + 2s;
    }
  }
  const int next_fec = active ? m_auto_rate.fec_percent() : -1;
  const bool fec_changed = m_auto_fec.exchange(next_fec) != next_fec;
  const bool mcs_changed = m_auto_mcs.exchange(next_mcs) != next_mcs;
  if (mcs_changed) m_request_apply_tx_mcs_index = true;
  if (mcs_changed || fec_changed) {
    m_console->info("Video auto rate {} MCS {} width {} MHz FEC {}% loss {}/{} "
                    "ground RSSI {} SNR {}",
                    mode == Mode::Fallback ? "fallback" : active ? "tracking" : "manual",
                    get_configured_tx_mcs_index(), width, effective_video_fec(),
                    q.missing, q.expected, q.signal.rssi, q.signal.snr);
  }
  if (active) next_width = m_auto_rate.requested_width(now, width, next_width);
  if (next_width == width) return;
  if (!openhd::wb::validate_air_channel_width_change(
          next_width, m_broadcast_cards.front(), m_console)) return;
  schedule_air_channel_change(s.wb_frequency, next_width, true);
}

void WBLink::wt_perform_rate_adjustment() {
  using namespace openhd::wb;
  if (!m_profile.is_air) return;  // Only done on air unit
  // Capacity estimation remains active in manual mode. The common camera
  // policy decides whether to apply it and can compare parallel transports.
  const auto& settings = m_settings->get_settings();
  const int mcs = get_configured_tx_mcs_index();
  const auto& card = m_broadcast_cards.at(0);
  // First we calculate the theoretical rate for the current "wifi config" aka
  // taking mcs index, channel width, ... into account
  const int max_rate_for_current_wifi_config =
      calculate_bitrate_for_wifi_config_kbits(
          card, settings.wb_frequency, settings.wb_air_tx_channel_width,
          mcs,
          settings.wb_video_rate_for_mcs_adjustment_percent, false);
  m_max_total_rate_for_current_wifi_config_kbits =
      max_rate_for_current_wifi_config;
  update_udp_data_rate_limit();
  // Subtract the FEC overhead from (video) bitrate
  const int video_radio_budget =
      settings.wb_udp_data_enabled
          ? max_rate_for_current_wifi_config *
                (100 - settings.wb_udp_data_link_budget_percent) / 100
          : max_rate_for_current_wifi_config;
  const int max_video_rate_for_current_wifi_fec_config =
      wifi_video_budget_kbits(
          AutoRate::video_budget(video_radio_budget, m_auto_mcs.load() >= 0),
          effective_video_fec(), settings.wb_air_tx_channel_width, mcs);
  // const auto stats=m_wb_txrx->get_rx_stats();
  // m_foreign_p_helper.update(stats.count_p_any,stats.count_p_valid);
  // m_console->debug("N foreign packets per second
  // :{}",m_foreign_p_helper.get_foreign_packets_per_second());
  if (m_max_video_rate_for_current_wifi_fec_config !=
          max_video_rate_for_current_wifi_fec_config ||
      m_rate_adjustment_frequency_changed) {
    m_rate_adjustment_frequency_changed = false;
    // Recalculate the capacity whenever the radio profile changes.
    m_console->debug(
        "MCS:{} ch_width:{} Calculated max_rate:{}, max_video_rate:{}",
        mcs, settings.wb_air_tx_channel_width,
        openhd::kbits_per_second_to_string(max_rate_for_current_wifi_config),
        openhd::kbits_per_second_to_string(
            max_video_rate_for_current_wifi_fec_config));
    m_max_video_rate_for_current_wifi_fec_config =
        max_video_rate_for_current_wifi_fec_config;
    m_recommended_video_bitrate_kbits = max_video_rate_for_current_wifi_fec_config;
    m_curr_n_rate_adjustments = 0;
    // Start fresh drop diagnostics for the new radio profile.
    m_frame_drop_helper.delay_for(std::chrono::seconds(5));
    m_primary_total_dropped_frames = 0;
    m_secondary_total_dropped_frames = 0;
  }
  // Extra x20 - thermal protection
  if (OHDPlatform::instance().is_x20()) {
    const int factor = !m_is_armed ? 50 : 100;
    const int x20_rate =
        m_thermal_protection_level > 0
            ? m_recommended_video_bitrate_kbits * 30 / 100 * factor / 100
            : m_recommended_video_bitrate_kbits * 70 / 100 * factor / 100;
    recommend_bitrate_to_encoder(x20_rate);
    return;
  }
  recommend_bitrate_to_encoder(m_recommended_video_bitrate_kbits);
}

void WBLink::recommend_bitrate_to_encoder(int recommended_video_bitrate_kbits) {
  // Since settings might change dynamically at run time, we constantly
  // recommend a bitrate to the encoder / camera - The camera is responsible for
  // "not doing anything" when we recommend the same bitrate to it multiple
  // times
  /*if(!m_opt_action_handler){
      m_console->debug("No action handler,cannot recommend bitrate to camera");
      return;
  }*/
  if (recommended_video_bitrate_kbits <= 0) {
    m_console->warn("Ignoring invalid bitrate recommendation: {} kBit/s",
                    recommended_video_bitrate_kbits);
    return;
  }
  const auto previous =
      m_last_announced_bitrate_kbits.exchange(recommended_video_bitrate_kbits);
  if (previous != recommended_video_bitrate_kbits) {
    m_console->debug("Recommending encoder bitrate {} kBit/s (previous: {})",
                     recommended_video_bitrate_kbits,
                     previous < 0 ? 0 : previous);
  } else {
    m_console->trace("Recommending unchanged encoder bitrate {} kBit/s",
                     recommended_video_bitrate_kbits);
  }
  openhd::LinkActionHandler::LinkBitrateInformation lb{};
  lb.recommended_encoder_bitrate_kbits = recommended_video_bitrate_kbits;
  // The queue limit is already in primary encoder units. Keep the actual
  // transport budget intact for telemetry, fixed traffic and other cameras.
  if (const int limited = m_auto_rate.queue.limit(recommended_video_bitrate_kbits);
      limited < recommended_video_bitrate_kbits)
    lb.primary_queue_cap_kbits = limited;
  lb.transport = openhd::bandwidth::Transport::WiFiBroadcast;
  lb.dynamic_enabled = openhd::LinkActionHandler::instance().video_auto_bitrate_enabled();
  openhd::LinkActionHandler::instance().action_request_bitrate_change_handle(
      lb);
}

size_t WBLink::calculate_history_size_from_ms(int window_ms,
                                              int packets_per_second) const {
  if (window_ms < WB_RETRANSMISSION_HISTORY_MIN_MS) {
    window_ms = WB_RETRANSMISSION_HISTORY_MIN_MS;
  }
  if (window_ms > WB_RETRANSMISSION_HISTORY_MAX_MS) {
    window_ms = WB_RETRANSMISSION_HISTORY_MAX_MS;
  }
  if (packets_per_second <= 0) {
    return WB_RETRANSMISSION_HISTORY_MIN_SIZE;
  }
  const int64_t desired =
      (static_cast<int64_t>(packets_per_second) * window_ms + 999) / 1000;
  size_t clamped = static_cast<size_t>(desired);
  if (clamped < WB_RETRANSMISSION_HISTORY_MIN_SIZE) {
    clamped = WB_RETRANSMISSION_HISTORY_MIN_SIZE;
  }
  if (clamped > WB_RETRANSMISSION_HISTORY_MAX_SIZE) {
    clamped = WB_RETRANSMISSION_HISTORY_MAX_SIZE;
  }
  return clamped;
}

void WBLink::apply_retransmission_history_window(int window_ms_video,
                                                 int window_ms_telemetry,
                                                 int window_ms_rc) {
  if (m_wb_tele_tx) {
    const auto stats = m_wb_tele_tx->get_latest_stats();
    const auto history_size_telemetry = calculate_history_size_from_ms(
        window_ms_telemetry, stats.current_injected_packets_per_second);
    const auto history_size_rc = calculate_history_size_from_ms(
        window_ms_rc, stats.current_injected_packets_per_second);
    m_wb_tele_tx->set_max_history_size_for_type(WB_PACKET_TYPE_TELEMETRY,
                                                history_size_telemetry);
    m_wb_tele_tx->set_max_history_size_for_type(WB_PACKET_TYPE_RC,
                                                history_size_rc);
  }
  for (auto& wb_tx : m_wb_video_tx_list) {
    if (!wb_tx) continue;
    const auto stats = wb_tx->get_latest_stats();
    const auto history_size_video = calculate_history_size_from_ms(
        window_ms_video, stats.current_injected_packets_per_second);
    wb_tx->set_max_history_size_for_type(WB_PACKET_TYPE_VIDEO,
                                         history_size_video);
  }
  if (m_wb_audio_tx) {
    const auto stats = m_wb_audio_tx->get_latest_stats();
    const auto history_size_telemetry = calculate_history_size_from_ms(
        window_ms_telemetry, stats.current_injected_packets_per_second);
    m_wb_audio_tx->set_max_history_size_for_type(WB_PACKET_TYPE_TELEMETRY,
                                                 history_size_telemetry);
  }
}

bool WBLink::try_schedule_work_item(
    const std::shared_ptr<WorkItem>& work_item) {
  std::unique_lock<std::mutex> lock(m_work_item_queue_mutex, std::try_to_lock);
  if (lock.owns_lock()) {
    if (m_work_item_queue.empty()) {
      m_console->debug("Adding work item {} to queue", work_item->TAG);
      m_work_item_queue.push(work_item);
      return true;
    }
    m_console->debug("Work queue full,cannot add {}", work_item->TAG);
    m_console->warn("Please try again later");
    return false;
  }
  // Most likely, the lock is hold by the wb_link thread currently performing a
  // previous work item - this is not an error, the user has to try changing
  // param X later.
  m_console->debug("Cannot get lock,cannot add {}", work_item->TAG);
  m_console->warn("Please try again later");
  return false;
}

void WBLink::transmit_telemetry_data(TelemetryTxPacket packet) {
  assert(packet.n_injections >= 1);
  // m_console->debug("N injections:{}",packet.n_injections);
  uint8_t packet_type = WB_PACKET_TYPE_TELEMETRY;
  if (packet.packet_type == TelemetryPacketType::RC) {
    packet_type = WB_PACKET_TYPE_RC;
  }
  const auto n_dropped = m_wb_tele_tx->enqueue_packet_dropping_with_type(
      packet.data, packet.n_injections, packet_type);
  if (n_dropped > 0) {
    m_console->debug("Telemetry queue jam, dropped {}", n_dropped);
  }
}

uint64_t WBLink::video_crypto_generation() const {
  return m_wb_txrx->video_crypto_generation();
}

void WBLink::transmit_video_data(
    int stream_index,
    const openhd::FragmentedVideoFrame& fragmented_video_frame) {
  assert(m_profile.is_air);
  if (stream_index < 0 ||
      stream_index >= static_cast<int>(m_wb_video_tx_list.size())) {
    m_console->debug("Invalid camera stream_index {}", stream_index);
    return;
  }
  if (m_air_close_video_in.load(std::memory_order_relaxed)) {
    m_console->debug("Video TX temporarily disabled");
    return;
  }
  if (m_thermal_protection_level.load(std::memory_order_relaxed) >=
      THERMAL_PROTECTION_VIDEO_DISABLED) {
    // Thermal protection disable video active, don't transmit video
    return;
  }
  // m_console->debug("Got {}",fragmented_video_frame.rtp_fragments.size());
  auto& subframe_queue = m_subframe_tx_queues[stream_index];
  if (subframe_queue.discard(fragmented_video_frame)) return;
  auto& tx = *m_wb_video_tx_list[stream_index];
  tx.set_encryption(false);
  // Preserve the user's encryption intent even when the optional provider is
  // absent. WBTxRx then drops these video packets rather than falling back to
  // plaintext. Binding, telemetry, and video without this flag are unaffected.
  tx.set_external_crypto(
      fragmented_video_frame.enable_ultra_secure_encryption);
  if (fragmented_video_frame.enable_ultra_secure_encryption &&
      !m_video_crypto_available) {
    if (!m_logged_missing_video_crypto) {
      m_console->warn(
          "Video encryption requested but is not available in the community "
          "build. Licensed builds provide this feature. For licensing, contact "
          "license@openhdfpv.com.");
      m_logged_missing_video_crypto = true;
    }
  }
  const int max_fec_block_size = get_max_fec_block_size();
  const int fec_perc = effective_video_fec();
  // The WB API returns occupied entries. Ignore later slices of the
  // same picture so subframe encoders do not bias the backlog measurement.
  if (stream_index == 0 && m_auto_mcs.load() >= 0 &&
      (!fragmented_video_frame.is_subframe_batch ||
       fragmented_video_frame.first_encoded_output != std::chrono::steady_clock::time_point{}))
    m_queue_meter.record(tx.get_tx_queue_available_size_approximate());
  int n_dropped_frames = 0;
  if (fragmented_video_frame.dirty_frame != nullptr) {
    // non rtp
    const auto res = tx.try_enqueue_frame(fragmented_video_frame.dirty_frame,
                                          max_fec_block_size, fec_perc,
                                          fragmented_video_frame.creation_time);
    if (!res) {
      // We dropped this frame
      n_dropped_frames = 1;
    }
  } else {
    const auto& original = fragmented_video_frame.rtp_fragments;
    std::vector<std::shared_ptr<std::vector<uint8_t>>> marked_fragments;
    if (!original.empty() && original.back()) {
      if (auto marked = openhd::wb_latency::stamp(*original.back(),
                                                 FEC_PACKET_MAX_PAYLOAD_SIZE,
                                                 openhd::wb_latency::monotonic_us())) {
        marked_fragments = original;
        marked_fragments.back() = std::move(marked);
      }
    }
    const auto& timed_fragments = marked_fragments.empty() ? original : marked_fragments;

    // Pushes out previous enqueued frames if there is not enough space in the
    // queue
    // A later slice must not evict an earlier slice of the same picture.
    const bool use_dropping_enqueue =
        fragmented_video_frame.may_replace_queued_video();

    if (use_dropping_enqueue) {
      const auto count_removed = tx.enqueue_block_dropping(
          timed_fragments, max_fec_block_size, fec_perc,
          fragmented_video_frame.creation_time);
      if (count_removed != 0) {
        openhd::log::get_default()->debug(
            "Cleared {} frames to make space for frame {}", count_removed,
            fragmented_video_frame.to_string());
        n_dropped_frames = count_removed;
      }
    } else {
      const auto res = tx.try_enqueue_block(
          timed_fragments, max_fec_block_size, fec_perc,
          fragmented_video_frame.creation_time);
      if (!res) {
        subframe_queue.reject(fragmented_video_frame);
        n_dropped_frames = 1;
        m_console->debug("TX enqueue video frame failed, queue size:{}",
                         tx.get_tx_queue_available_size_approximate());
      }
    }
  }
  if (n_dropped_frames != 0) {
    m_frame_drop_helper.notify_dropped_frame(n_dropped_frames);
    if (stream_index == 0) {
      m_primary_total_dropped_frames += n_dropped_frames;
      m_auto_pending_drops += n_dropped_frames;
    } else {
      m_secondary_total_dropped_frames += n_dropped_frames;
    }
  }
}

void WBLink::transmit_audio_data(const openhd::AudioPacket& audio_packet) {
  if (m_wb_audio_tx) {
    m_wb_audio_tx->try_enqueue_packet(audio_packet.data);
  }
}

void WBLink::reset_all_rx_stats() {
  m_wb_txrx->rx_reset_stats();
  for (auto& rx : m_wb_video_rx_list) {
    rx->reset_stream_stats();
  }
  m_wb_tele_rx->reset_stream_stats();
}

openhd::WifiSpace WBLink::get_current_frequency_channel_space() const {
  return openhd::get_space_from_frequency(
      m_settings->get_settings().wb_frequency);
}

bool WBLink::lock_to_scanned_air_channel(int frequency, int rx_width,
                                         int tx_width) {
  if (!apply_frequency_and_channel_width(frequency, rx_width, tx_width)) {
    m_console->warn("Could not lock Ground to scanned Air channel {}@{}MHz",
                    frequency, rx_width);
    return false;
  }
  // The explicitly discovered channel supersedes an earlier manual handover.
  m_gnd_pending_frequency = -1;
  m_gnd_switch_rollback_state.active = false;
  m_gnd_curr_rx_frequency = frequency;
  m_gnd_curr_rx_channel_width = rx_width;
  m_management_gnd->m_air_reported_curr_frequency = -1;
  m_management_gnd->m_air_reported_curr_channel_width = -1;
  m_gnd_last_valid_rx_count = m_wb_txrx->get_rx_stats().count_p_valid;
  m_gnd_last_valid_rx = std::chrono::steady_clock::now();
  m_settings->unsafe_get_settings().wb_frequency = frequency;
  m_settings->unsafe_get_settings().wb_gnd_rx_channel_width = rx_width;
  m_settings->persist();
  return true;
}

void WBLink::perform_channel_scan(
    const openhd::LinkActionHandler::ScanChannelsParam& scan_channels_params) {
  if (scan_channels_params.use_nexmon) {
    perform_nexmon_scan(scan_channels_params);
    return;
  }
  const WiFiCard& card = m_broadcast_cards.at(0);
  auto channels_to_scan = openhd::wb::get_scan_channels_frequencies(
      card, scan_channels_params.channels_to_scan);
  if (channels_to_scan.empty()) {
    m_console->warn("No channels to scan, return early");
    return;
  }
  if (m_settings->get_settings().wb_enable_esp_analyse) {
    if (const auto esp=openhd::latest_esp_analysis()) {
      openhd::prioritize_esp_channels(channels_to_scan,*esp);
      m_console->info("ESP discovery: {} RF candidates first, then legacy fallback",esp->priority_mhz.size());
    } else m_console->warn("ESP analysis unavailable/stale; using legacy channel search");
  }
  // const auto channel_widths_to_scan=
  //         openhd::wb::get_scan_channels_bandwidths(scan_channels_params.check_20Mhz_channel_width_if_card_supports,
  //                                                  scan_channels_params.check_40Mhz_channel_width_if_card_supports);
  // if(channel_widths_to_scan.empty()){
  //   m_console->warn("No channel_widths to scan, return early");
  //   return;
  // }
  std::vector<uint16_t> channel_widths_to_scan;
  const auto width_mask = scan_channels_params.channel_widths_mask;
  if (width_mask != 0) {
    if (width_mask & openhd::LinkActionHandler::scan_channel_width_bit(10)) {
      channel_widths_to_scan.push_back(10);
    }
    if (width_mask & openhd::LinkActionHandler::scan_channel_width_bit(20)) {
      channel_widths_to_scan.push_back(20);
    }
    if (width_mask & openhd::LinkActionHandler::scan_channel_width_bit(40)) {
      channel_widths_to_scan.push_back(40);
    }
    if (width_mask & openhd::LinkActionHandler::scan_channel_width_bit(80)) {
      channel_widths_to_scan.push_back(80);
    }
  }
  if (channel_widths_to_scan.empty()) {
    // We only scan 20Mhz by default; management frames are always 20Mhz,
    // then we switch to the reported air unit width.
    channel_widths_to_scan = {20};
  } else if (scan_channels_params.required_air_width_mhz == 0 &&
             std::find(channel_widths_to_scan.begin(), channel_widths_to_scan.end(),
                       20) == channel_widths_to_scan.end()) {
    // Keep the management-frame fallback for legacy scan requests.
    channel_widths_to_scan.insert(channel_widths_to_scan.begin(), 20);
    m_console->debug(
        "Channel scan added 20MHz to ensure management frame detection");
  }

  auto stats_current = openhd::LinkActionHandler::instance().get_link_stats();
  stats_current.gnd_operating_mode.operating_mode = 1;
  openhd::LinkActionHandler::instance().update_link_stats(stats_current);

  struct ScanResult {
    bool success = false;
    int frequency = 0;
    int channel_width = 0;
  };
  ScanResult result{false, 0, 0};
  // Note: We intentionally do not modify the persistent settings here
  m_console->debug(
      "Channel scan N channels to scan:{} N channel widths to scan:{}",
      channels_to_scan.size(), channel_widths_to_scan.size());
  bool done_early = false;
  // We need to loop through all possible channels
  for (int i = 0; i < channels_to_scan.size(); i++) {
    const auto& channel = channels_to_scan[i];
    if (done_early) break;
    // Try each requested channel width.
    for (const auto& channel_width : channel_widths_to_scan) {
      const auto requested_channel_width = channel_width;
      auto scan_channel_width = channel_width;
      if (requested_channel_width == 80) {
        m_console->warn(
            "80Mhz channel width requested during scan, downgrading to 40Mhz");
        scan_channel_width = 40;
      }
      // Return early in some cases (e.g. when we have a low loss and are quite
      // certain about a frequency)
      if (done_early) break;
      // Skip channels / frequencies the card doesn't support anyways
      if (!openhd::wb::any_card_support_frequency(
              channel.frequency, m_broadcast_cards, m_console)) {
        continue;
      }
      // set new frequency, reset the packet count, sleep, then check if any
      // openhd packets have been received
      const bool freq_success = apply_frequency_and_channel_width(
          channel.frequency, scan_channel_width, scan_channel_width);
      if (!freq_success) {
        m_console->warn("Cannot scan [{}] {}Mhz@{}Mhz", channel.channel,
                        channel.frequency, scan_channel_width);
        continue;
      }
      openhd::LinkActionHandler::ScanChannelsProgress tmp{};
      tmp.channel_mhz = (int)channel.frequency;
      tmp.channel_width_mhz = scan_channel_width;
      tmp.success = false;
      tmp.progress =
          OHDUtil::calculate_progress_perc(i, (int)channels_to_scan.size());
      openhd::LinkActionHandler::instance().add_scan_channels_progress(tmp);
      // Disable injection during scan
      m_wb_txrx->set_passive_mode(true);
      // sleeep a bit - some cards /drivers might need time switching
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      m_console->debug("Scanning [{}] {}Mhz@{}Mhz", channel.channel,
                       channel.frequency, scan_channel_width);
      reset_all_rx_stats();
      m_management_gnd->m_air_reported_curr_frequency = -1;
      m_management_gnd->m_air_reported_curr_channel_width = -1;
      std::this_thread::sleep_for(std::chrono::seconds(2));
      const auto n_likely_openhd_packets =
          m_wb_txrx->get_rx_stats().curr_n_likely_openhd_packets;
      // If we got what looks to be openhd packets, sleep a bit more such that
      // we can reliably get a management frame
      if (n_likely_openhd_packets > 0) {
        m_console->debug("Got {} likely openhd packets, sleep a bit more",
                         n_likely_openhd_packets);
        const auto begin_long_listen = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - begin_long_listen <
               std::chrono::seconds(5)) {
          const int air_center_frequency =
              m_management_gnd->m_air_reported_curr_frequency;
          const int air_tx_channel_width =
              m_management_gnd->m_air_reported_curr_channel_width;
          const bool has_received_management =
              air_center_frequency == channel.frequency &&
              scan_channels_params.accepts_air_width(air_tx_channel_width);
          if (has_received_management) {
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
      }
      const auto packet_loss =
          m_wb_txrx->get_rx_stats().curr_lowest_packet_loss;
      const auto n_valid_packets = m_wb_txrx->get_rx_stats().count_p_valid;
      const int air_center_frequency =
          m_management_gnd->m_air_reported_curr_frequency;
      const int air_tx_channel_width =
          m_management_gnd->m_air_reported_curr_channel_width;
      m_console->debug(
          "Got {} packets on {}@{} air_reports:[{}@{}] with loss {}%",
          n_valid_packets, channel.frequency, scan_channel_width,
          air_center_frequency, air_tx_channel_width, packet_loss);
      if (n_valid_packets > 0 && air_center_frequency > 0 &&
          scan_channels_params.accepts_air_width(air_tx_channel_width) &&
          channel.frequency == air_center_frequency) {
        m_console->debug("Found air unit");
        result.frequency = channel.frequency;
        result.channel_width = air_tx_channel_width;
        result.success = true;
        m_console->debug("Air unit detected: {} MHz @ {} MHz width",
                         result.frequency, result.channel_width);
        done_early = true;
      }
    }
  }
  if (result.success) {
    result.success = lock_to_scanned_air_channel(
        result.frequency, result.channel_width, openhd::DEFAULT_GND_RX_CHANNEL_WIDTH);
  }
  if (!result.success) {
    m_console->warn("Channel scan failure, restore local settings");
    apply_frequency_and_channel_width_from_settings();
    result.frequency = 0;
    result.channel_width = 0;
  } else {
    m_console->debug("Channel scan success, {}@{}Mhz", result.frequency,
                     result.channel_width);
  }
  openhd::LinkActionHandler::ScanChannelsProgress tmp{};
  tmp.channel_mhz = (int)result.frequency;
  tmp.channel_width_mhz = result.channel_width;
  tmp.success = result.success;
  tmp.progress = 100;
  openhd::LinkActionHandler::instance().add_scan_channels_progress(tmp);
}

void WBLink::perform_channel_analyze(int channels_to_scan, int scan_profile) {
  const int observation_multiplier = scan_profile == 0 ? 2 : 4;
  const int sweep_count = scan_profile == 2 ? 2 : 1;
  if (m_settings->get_settings().wb_enable_esp_analyse) {
    if (const auto esp=openhd::latest_esp_analysis()) {
      const auto& card=m_broadcast_cards.at(0);
      const auto allowed=channels_to_scan==2 ? openhd::frequencies_to_channels(card.supported_frequencies_5G) :
          openhd::wb::get_analyze_channels_frequencies(card,channels_to_scan);
      std::vector<openhd::EspRfChannel> measured;
      for(const auto& channel:allowed) {
        const auto found=std::find_if(esp->channels.begin(),esp->channels.end(),[&](const auto& c){return c.frequency_mhz==channel.frequency;});
        if(found!=esp->channels.end()) measured.push_back(*found);
      }
      if(!measured.empty()) {
        static uint32_t sequence=0;
        const uint32_t batch=(m_profile.is_air ? 0x40000000u : 0x20000000u) | (++sequence & 0x1fffffffu);
        for(size_t offset=0;offset<measured.size();offset+=30) {
          openhd::LinkActionHandler::AnalyzeChannelsResult result{};
          result.rf_sampled_busy=true; result.rf_batch_id=batch;
          result.rf_page_offset=offset; result.rf_total_channels=measured.size();
          const size_t count=std::min<size_t>(30,measured.size()-offset);
          for(size_t i=0;i<count;i++) {
            result.channels_mhz[i]=measured[offset+i].frequency_mhz;
            result.rf_busy_centipercent[i]=measured[offset+i].busy_centipercent;
          }
          result.progress=100*(offset+count)/measured.size();
          openhd::LinkActionHandler::instance().add_analyze_result(result);
        }
        m_console->info("ESP background analysis: {} channels, primary radio unchanged",measured.size());
        return;
      }
    }
    m_console->warn("ESP analysis unavailable for requested band; using legacy analysis");
  }
  if(m_profile.is_air) {
    m_console->warn("ESP analysis lost availability; Air primary radio remains unchanged");
    return;
  }
  // Prefer the primary Devourer survey: it provides NHM/CLM as well as
  // packets. An installed internal-Wi-Fi helper is not proof it can be leased.
  if (!m_wb_txrx->uses_devourer() && openhd::NexmonScout::installed()) {
    perform_nexmon_analyze(channels_to_scan, scan_profile);
    return;
  }
  struct PauseChannelUpdates {
    ManagementGround* ground;
    explicit PauseChannelUpdates(ManagementGround* value) : ground(value) {
      if (ground) ground->set_channel_updates_enabled(false);
    }
    ~PauseChannelUpdates() {
      if (ground) ground->set_channel_updates_enabled(true);
    }
  } pause_channel_updates(m_management_gnd.get());
  if (m_wb_txrx->uses_devourer()) {
    const auto& card = m_broadcast_cards.at(0);
    const auto channels = openhd::wb::get_analyze_channels_frequencies(card, channels_to_scan);
    if (channels.empty()) return;
    // Retune without resuming injection between bins. Restore the configured
    // channel and user passive-mode preference even if a USB operation throws.
    struct RestoreChannel {
      std::function<void()> restore;
      ~RestoreChannel() { try { restore(); } catch (...) {} }
    } restore{[this] {
      if (!apply_frequency_and_channel_width_from_settings()) {
        m_wb_txrx->set_passive_mode(true);
        m_console->error("Channel survey could not restore the configured channel; injection stays paused");
      }
    }};
    auto stats = openhd::LinkActionHandler::instance().get_link_stats();
    stats.gnd_operating_mode.operating_mode = 2;
    openhd::LinkActionHandler::instance().update_link_stats(stats);
    m_wb_txrx->set_passive_mode(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const uint32_t batch = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::vector<openhd::wb::ChannelSurveyAverage> averages(channels.size());
    size_t measured_channels = 0;
    for (int sweep = 0; sweep < sweep_count; ++sweep) {
      for (size_t i = 0; i < channels.size(); ++i) {
        uint16_t packed = 0x3fff, count = 0; // failed tune/observation, not a quiet bin
        if (m_wb_txrx->set_devourer_channel(channels[i].frequency, 20)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(30));
          reset_all_rx_stats();
          const auto sample = m_wb_txrx->measure_devourer_survey(0, 5 * observation_multiplier);
          // Packet reception remains measurable even when CCX is unsupported.
          packed = 0;
          const auto rx = m_wb_txrx->get_rx_stats();
          const auto foreign = rx.count_p_any >= rx.count_p_valid
                                   ? rx.count_p_any - rx.count_p_valid : 0;
          count = static_cast<uint16_t>(std::min<uint64_t>(foreign, UINT16_MAX));
          if (sample) {
            packed = (sample->nhm_valid ? 0x8000 : 0) |
                     (sample->busy_valid ? 0x4000 : 0) |
                     (std::min<int>(100, sample->nhm_env_percent) << 7) |
                     std::min<int>(100, sample->busy_percent);
          }
        } else {
          m_console->warn("Channel survey could not tune {}MHz", channels[i].frequency);
        }
        averages[i].add(count, packed);
        measured_channels = std::max(measured_channels, i + 1);
        // Publish cumulative pages so a dropped progress packet is repaired by
        // the next update, including band lists longer than 30 channels.
        for (size_t offset = 0; offset < measured_channels; offset += 30) {
          openhd::LinkActionHandler::AnalyzeChannelsResult result{};
          result.devourer_survey = true;
          result.rf_batch_id = batch;
          result.rf_page_offset = offset;
          result.rf_total_channels = channels.size();
          result.progress = OHDUtil::calculate_progress_perc(sweep * channels.size() + i + 1, sweep_count * channels.size());
          for (size_t j = 0; j < 30 && offset + j < measured_channels; ++j) {
            result.channels_mhz[j] = channels[offset + j].frequency;
            result.foreign_packets[j] = averages[offset + j].packets();
            result.survey_metrics[j] = averages[offset + j].metrics();
          }
          openhd::LinkActionHandler::instance().add_analyze_result(result);
        }
      }
    }
    return;
  }
  const auto analyze_begin = std::chrono::steady_clock::now();
  struct AnalyzeResult {
    int frequency;
    int n_foreign_packets;
  };
  const WiFiCard& card = m_broadcast_cards.at(0);
  const auto channels_to_analyze =
      openhd::wb::get_analyze_channels_frequencies(card, channels_to_scan);
  auto stats_current = openhd::LinkActionHandler::instance().get_link_stats();
  stats_current.gnd_operating_mode.operating_mode = 2;
  openhd::LinkActionHandler::instance().update_link_stats(stats_current);
  std::vector<AnalyzeResult> results{};
  std::vector<openhd::wb::ChannelSurveyAverage> averages(channels_to_analyze.size());
  for (int sweep = 0; sweep < sweep_count; ++sweep) {
    for (int i = 0; i < channels_to_analyze.size(); i++) {
      const auto channel = channels_to_analyze[i];
      // We use fixed 20Mhz during analyze (management frames are always 20Mhz).
      const int channel_width = 20;
      // set new frequency, reset the packet count, sleep, then check if any
      // openhd packets have been received
      apply_frequency_and_channel_width(channel.frequency, channel_width, 20);
      // Disable injection during analyze
      m_wb_txrx->set_passive_mode(true);
      // Sleep a bit to give the card time to switch
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      m_console->debug("Analyzing [{}] {}Mhz@{}Mhz", channel.channel,
                       channel.frequency, channel_width);
      reset_all_rx_stats();
      std::this_thread::sleep_for(std::chrono::seconds(4 * observation_multiplier));
      const auto stats = m_wb_txrx->get_rx_stats();
      const auto n_foreign_packets = stats.count_p_any >= stats.count_p_valid
          ? stats.count_p_any - stats.count_p_valid : 0;
      m_console->debug("Got {} foreign packets {}:{}", n_foreign_packets,
                       stats.count_p_any, stats.count_p_valid);
      averages[i].add(static_cast<uint16_t>(std::min<uint64_t>(n_foreign_packets, UINT16_MAX)), 0);
      const AnalyzeResult averaged{(int)channel.frequency, averages[i].packets()};
      if (i >= results.size()) results.push_back(averaged);
      else results[i] = averaged;

      // Packet-only backends also need pagination for full band scans.
      // Reuse the reserved page metadata without claiming NHM/CLM support.
      for (size_t offset = 0; offset < results.size(); offset += 30) {
        openhd::LinkActionHandler::AnalyzeChannelsResult tmp{};
        tmp.rf_batch_id = std::chrono::duration_cast<std::chrono::milliseconds>(
            analyze_begin.time_since_epoch()).count();
        tmp.rf_page_offset = offset;
        tmp.rf_total_channels = channels_to_analyze.size();
        for (size_t j = 0; j < 30 && offset + j < results.size(); ++j) {
          tmp.channels_mhz[j] = results[offset + j].frequency;
          tmp.foreign_packets[j] = static_cast<uint16_t>(
              std::clamp(results[offset + j].n_foreign_packets, 0, (int)UINT16_MAX));
        }
        tmp.progress = OHDUtil::calculate_progress_perc(
            sweep * channels_to_analyze.size() + i + 1,
            sweep_count * channels_to_analyze.size());
        openhd::LinkActionHandler::instance().add_analyze_result(tmp);
      }
    }
  }
  /*std::stringstream ss;
  for(int i=0;i<results.size();i++){
      ss<<results[i].frequency<<"@"<<results[i].n_foreign_packets<<"\n";
  }
  m_console->debug("{}",ss.str().c_str());*/
  re_enable_injection_unless_user_passive_mode_enabled();
  m_console->debug(
      "Done analyzing, took:{}",
      MyTimeHelper::R(std::chrono::steady_clock::now() - analyze_begin));
  // Go back to the previous frequency
  apply_frequency_and_channel_width_from_settings();
}

void WBLink::wt_perform_rc_settings_protocol_if_enabled() {
  if (!m_profile.is_air) return;
  const auto& settings = m_settings->get_settings();
  const int base_channel = settings.wb_enable_rc_openhd_control
      ? settings.wb_rc_settings_base_channel : 0;
  if (m_active_lua_base_channel != base_channel) {
    m_rc_settings_protocol.reset();
    m_active_lua_base_channel = base_channel;
  }
  if (base_channel == 0) return;
  const auto channels = m_rc_channel_helper.get_fc_reported_rc_channels();
  if (!channels) return;
  const auto command = m_rc_settings_protocol.update(
      *channels, base_channel);
  if (!command) return;

  bool accepted = false;
  switch (command->setting_id) {
    case 1: {  // Frequency: 1..14 are 2.4GHz Wi-Fi channels, otherwise MHz/5.
      const int frequency = command->value == 14
                                ? 2484
                                : command->value >= 1 && command->value <= 13
                                      ? 2407 + command->value * 5
                                      : command->value * 5;
      accepted = request_set_frequency(frequency);
      break;
    }
    case 2: {  // Bandwidth enum: 0=10, 1=20, 2=40MHz.
      static constexpr std::array<int, 3> widths{10, 20, 40};
      if (command->value < widths.size())
        accepted = request_set_air_tx_channel_width(widths[command->value]);
      break;
    }
    case 3:
      accepted = request_set_air_mcs_index(command->value);
      break;
    case 4:
      accepted = request_set_tx_power_level(command->value);
      break;
    case 6:  // FHSS enable, Devourer only.
      if (command->value <= 1 && m_wb_txrx && m_wb_txrx->uses_devourer()) {
        auto& mutable_settings = m_settings->unsafe_get_settings();
        mutable_settings.wb_enable_fhss = command->value == 1;
        if (mutable_settings.wb_enable_fhss) {
          mutable_settings.wb_enable_adaptive_channel = false;
          mutable_settings.wb_enable_redundant_tx = false;
          m_wb_txrx->set_enable_redundant_tx(false);
          reset_adaptive_channel_selection();
        }
        m_settings->persist();
        accepted = true;
      }
      break;
    default:
      break;
  }
  if (accepted) {
    m_console->info("RC settings command accepted: id={} value={} seq={}",
                    command->setting_id, command->value, command->sequence);
  } else {
    m_console->warn("RC settings command rejected: id={} value={} seq={}",
                    command->setting_id, command->value, command->sequence);
  }
}

void WBLink::wt_perform_mcs_via_rc_channel_if_enabled() {
  if (!m_profile.is_air || !m_radio_available ||
      !m_broadcast_cards.front().supports_openhd_wifibroadcast() ||
      !wifi_card_supports_variable_mcs(m_broadcast_cards.front())) {
    return;
  }
  const int channel = m_settings->get_rc_channel(
      &openhd::WBLinkSettings::wb_mcs_index_via_rc_channel);
  if (channel <= openhd::WB_MCS_INDEX_VIA_RC_CHANNEL_OFF) return;
  // 1= channel number 1 aka array index 0
  const int channel_index = channel - 1;
  const auto mcs_from_rc_opt =
      m_rc_channel_helper.get_mcs_from_rc_channel(
          channel_index, m_console, m_settings->get_rc_ranges(&openhd::WBLinkSettings::wb_mcs_rc_ranges));
  if (!mcs_from_rc_opt.has_value()) {
    return;
  }
  const auto& mcs_from_rc = mcs_from_rc_opt.value();
  const auto& settings = m_settings->get_settings();
  if (settings.wb_air_mcs_index != mcs_from_rc) {
    m_console->debug("RC CHANNEL - changing MCS from {} to {} ",
                     settings.wb_air_mcs_index, mcs_from_rc);
    m_settings->unsafe_get_settings().wb_air_mcs_index = mcs_from_rc;
    m_settings->persist();
    m_request_apply_tx_mcs_index = true;
  }
}

void WBLink::wt_perform_bw_via_rc_channel_if_enabled() {
  if (!m_profile.is_air || !m_radio_available ||
      !m_broadcast_cards.front().supports_openhd_wifibroadcast()) {
    return;
  }
  const int channel = m_settings->get_rc_channel(
      &openhd::WBLinkSettings::wb_bw_via_rc_channel);
  if (channel <= openhd::WB_BW_VIA_RC_CHANNEL_OFF) return;
  const auto& settings = m_settings->get_settings();
  const auto opt_rc_bw = m_rc_channel_helper.get_bw_from_rc_channel(
      channel, m_settings->get_rc_ranges(&openhd::WBLinkSettings::wb_bw_rc_ranges));
  if (!opt_rc_bw.has_value()) return;
  const auto rc_bw = opt_rc_bw.value();
  if (rc_bw == 40 &&
      !wifi_card_supports_40Mhz_channel_width_injection(m_broadcast_cards.front()))
    return;
  if (settings.wb_air_tx_channel_width == rc_bw) {
    m_pending_rc_channel_width = 0;
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (m_pending_rc_channel_width.load() == rc_bw &&
      now < m_next_rc_bandwidth_retry) {
    return;
  }
  // A queued change can be rolled back by the radio transaction. While fresh
  // RC still requests this width, retry without flooding the radio work queue.
  m_pending_rc_channel_width = rc_bw;
  m_next_rc_bandwidth_retry = now + std::chrono::seconds(2);
  m_console->debug("RC CHANNEL - changing BW from {} to {} ",
                   settings.wb_air_tx_channel_width, rc_bw);
  request_set_air_tx_channel_width(rc_bw);
}

void WBLink::wt_perform_tx_mode_via_rc_channel_if_enabled() {
  if (!m_profile.is_air) {
    return;
  }
  const auto& settings = m_settings->get_settings();
  if (settings.wb_tx_mode_via_rc_channel <=
      openhd::WB_TX_MODE_VIA_RC_CHANNEL_OFF) {
    return;
  }
  const auto tx_mode_opt = m_rc_channel_helper.get_tx_mode_from_rc_channel(
      settings.wb_tx_mode_via_rc_channel,
      m_settings->get_rc_ranges(&openhd::WBLinkSettings::wb_tx_mode_rc_ranges));
  if (!tx_mode_opt.has_value()) {
    return;
  }
  const int tx_mode = static_cast<int>(tx_mode_opt.value());
  if (m_rc_tx_mode_override.exchange(tx_mode) == tx_mode) {
    return;
  }
  switch (tx_mode_opt.value()) {
    case openhd::wb::RCChannelHelper::TxMode::OFF:
      m_console->debug("RC CHANNEL - disabling WB transmissions");
      m_wb_txrx->set_passive_mode(true);
      break;
    case openhd::wb::RCChannelHelper::TxMode::PIT:
      m_console->debug("RC CHANNEL - setting WB pit tx mode");
      re_enable_injection_unless_user_passive_mode_enabled();
      m_request_apply_tx_power = true;
      break;
    case openhd::wb::RCChannelHelper::TxMode::NORMAL:
      m_console->debug("RC CHANNEL - setting WB normal tx mode");
      re_enable_injection_unless_user_passive_mode_enabled();
      m_request_apply_tx_power = true;
      break;
  }
}

void WBLink::wt_perform_fhss_via_rc_channel_if_enabled() {
  if (!m_profile.is_air) {
    return;
  }
  if (!m_wb_txrx || !m_wb_txrx->uses_devourer()) {
    return;
  }
  const auto& settings = m_settings->get_settings();
  if (settings.wb_fhss_via_rc_channel <=
      openhd::WB_FHSS_VIA_RC_CHANNEL_OFF) {
    return;
  }
  const auto opt_rc_fhss = m_rc_channel_helper.get_fhss_from_rc_channel(
      settings.wb_fhss_via_rc_channel,
      m_settings->get_rc_ranges(&openhd::WBLinkSettings::wb_fhss_rc_ranges));
  if (!opt_rc_fhss.has_value()) {
    return;
  }
  const bool rc_fhss_enable = opt_rc_fhss.value();
  if (settings.wb_enable_fhss != rc_fhss_enable) {
    m_console->info("RC CHANNEL - changing FHSS enable from {} to {}",
                    settings.wb_enable_fhss, rc_fhss_enable);
    auto& mutable_settings = m_settings->unsafe_get_settings();
    mutable_settings.wb_enable_fhss = rc_fhss_enable;
    if (rc_fhss_enable) {
      mutable_settings.wb_enable_adaptive_channel = false;
      mutable_settings.wb_enable_redundant_tx = false;
      m_wb_txrx->set_enable_redundant_tx(false);
      reset_adaptive_channel_selection();
    } else if (m_devourer_fhss_running) {
      m_wb_txrx->stop_devourer_fhss();
      m_devourer_fhss_running = false;
      const auto current = m_settings->snapshot();
      m_wb_txrx->set_devourer_channel(
          current.wb_frequency,
          m_profile.is_air
              ? static_cast<int>(current.wb_air_tx_channel_width)
              : m_gnd_curr_rx_channel_width.load());
    }
    m_settings->persist();
  }
}

void WBLink::update_arming_state(bool armed) {
  m_console->debug("update arming state, armed: {}", armed);
  // We just update the internal armed / disarmed state and then call
  // apply_tx_power - it will set the right tx power if the user enabled it
  m_is_armed = armed;
  m_request_apply_tx_power = true;
}

void WBLink::gnd_note_channel_switch_attempt(int previous_frequency,
                                             int previous_channel_width,
                                             int new_frequency,
                                             int new_channel_width,
                                             uint32_t transaction_id) {
  if (!m_profile.is_ground()) {
    return;
  }
  if (transaction_id == 0 && previous_frequency == new_frequency &&
      previous_channel_width == new_channel_width) {
    m_gnd_switch_rollback_state.active = false;
    return;
  }
  auto& state = m_gnd_switch_rollback_state;
  state.active = true;
  state.previous_frequency = previous_frequency;
  state.previous_channel_width = previous_channel_width;
  state.attempted_frequency = new_frequency;
  state.attempted_channel_width = new_channel_width;
  state.transaction_id = transaction_id;
  state.baseline_count_p_valid = m_wb_txrx->get_rx_stats().count_p_valid;
  state.switch_tp = std::chrono::steady_clock::now();
  m_console->debug(
      "Ground switch armed rollback prev:{}@{}MHz attempt:{}@{}MHz "
      "baseline_valid:{}",
      state.previous_frequency, state.previous_channel_width,
      state.attempted_frequency, state.attempted_channel_width,
      state.baseline_count_p_valid);
}

void WBLink::wt_gnd_perform_channel_switch_rollback_check() {
  if (!m_profile.is_ground() || m_settings->get_settings().wb_enable_fhss) {
    return;
  }
  auto& state = m_gnd_switch_rollback_state;
  if (!state.active) {
    return;
  }
  const auto elapsed_since_switch =
      std::chrono::steady_clock::now() - state.switch_tp;
  const auto rx_stats = m_wb_txrx->get_rx_stats();
  const bool got_new_valid_packets =
      rx_stats.count_p_valid > state.baseline_count_p_valid;
  if (got_new_valid_packets) {
    m_console->debug(
        "Ground switch healthy {}@{}MHz valid {}->{}",
        state.attempted_frequency, state.attempted_channel_width,
        state.baseline_count_p_valid, rx_stats.count_p_valid);
    state.active = false;
    m_settings->unsafe_get_settings().wb_frequency =
        state.attempted_frequency;
    m_settings->unsafe_get_settings().wb_gnd_rx_channel_width =
        state.attempted_channel_width;
    m_settings->persist(false);
    return;
  }
  if (elapsed_since_switch < GND_SWITCH_ROLLBACK_TIMEOUT) {
    return;
  }
  m_console->warn(
      "Ground switch rollback after {}ms without valid RX packets. "
      "reverting {}@{}MHz -> {}@{}MHz",
      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed_since_switch)
          .count(),
      state.attempted_frequency, state.attempted_channel_width,
      state.previous_frequency, state.previous_channel_width);
  const int revert_frequency = state.previous_frequency > 0
                                   ? state.previous_frequency
                                   : static_cast<int>(
                                         m_settings->get_settings().wb_frequency);
  const int revert_channel_width =
      state.previous_channel_width == 10 ||
              state.previous_channel_width == 20 ||
              state.previous_channel_width == 40
          ? state.previous_channel_width
          : openhd::DEFAULT_GND_RX_CHANNEL_WIDTH;
  m_gnd_curr_rx_frequency = revert_frequency;
  m_gnd_curr_rx_channel_width = revert_channel_width;
  m_settings->unsafe_get_settings().wb_frequency = revert_frequency;
  m_settings->unsafe_get_settings().wb_gnd_rx_channel_width =
      revert_channel_width;
  m_settings->persist(false);
  state.active = false;
  if (m_management_gnd) {
    m_management_gnd->m_air_reported_curr_frequency = -1;
    m_management_gnd->m_air_reported_curr_channel_width = -1;
  }
  const bool reverted =
      apply_frequency_and_channel_width(revert_frequency, revert_channel_width,
                                         openhd::DEFAULT_GND_RX_CHANNEL_WIDTH);
  if (!reverted) {
    m_console->warn("Ground rollback apply failed {}@{}MHz", revert_frequency,
                    revert_channel_width);
  }
}

void WBLink::wt_gnd_recover_channel_width() {
  using Clock = std::chrono::steady_clock;
  using namespace std::chrono_literals;
  const auto now = Clock::now();
  const auto valid_rx = m_wb_txrx->get_rx_stats().count_p_valid;
  if (valid_rx != m_gnd_last_valid_rx_count) {
    m_gnd_last_valid_rx_count = valid_rx;
    m_gnd_last_valid_rx = now;
  }
  if (now - m_gnd_last_valid_rx < 1500ms || now < m_gnd_next_width_probe ||
      m_gnd_switch_rollback_state.active || m_gnd_pending_frequency > 0) {
    return;
  }

  const int current_width = m_gnd_curr_rx_channel_width.load();
  const auto& settings = m_settings->get_settings();
  const bool automatic = settings.wb_auto_rate && settings.wb_fast_repair &&
                         !settings.wb_enable_adaptive_channel;
  // Air falls back to 20 MHz on feedback loss. If every announcement was
  // lost, a Ground unit still listening at 40 MHz must be able to follow.
  if (current_width != 10 && current_width != 20 &&
      !(automatic && current_width == 40)) return;
  const int probe_width = current_width == 20 ? 10 : 20;
  const int frequency = m_gnd_curr_rx_frequency > 0
                            ? m_gnd_curr_rx_frequency.load()
                            : m_settings->get_settings().wb_frequency;
  if (!openhd::wb::validate_frequency_change(
          frequency, probe_width, m_broadcast_cards, m_console)) {
    m_gnd_next_width_probe = now + 8s;
    return;
  }
  {
    std::lock_guard<std::mutex> lock(m_work_item_queue_mutex);
    if (!m_work_item_queue.empty()) return;
  }

  // Air may have changed width after all of its PREPARE packets were lost.
  // Probe only the current frequency and require a new Air channel report.
  m_console->debug("Ground bandwidth recovery probing {}@{}MHz from {}MHz",
                   frequency, probe_width, current_width);
  const bool tuned = apply_frequency_and_channel_width(
      frequency, probe_width, openhd::DEFAULT_GND_RX_CHANNEL_WIDTH, true);
  if (tuned) {
    const auto listening_since = Clock::now();
    while (m_work_thread_run && Clock::now() - listening_since < 1500ms) {
      if (m_management_gnd->has_channel_announcement_since(
              frequency, probe_width, listening_since)) {
        m_gnd_curr_rx_frequency = frequency;
        m_gnd_curr_rx_channel_width = probe_width;
        auto& settings = m_settings->unsafe_get_settings();
        settings.wb_frequency = frequency;
        settings.wb_gnd_rx_channel_width = probe_width;
        m_settings->persist(false);
        m_gnd_last_valid_rx = Clock::now();
        re_enable_injection_unless_user_passive_mode_enabled();
        m_console->info("Ground bandwidth recovery found Air at {}@{}MHz",
                        frequency, probe_width);
        return;
      }
      std::this_thread::sleep_for(20ms);
    }
  }
  if (!apply_frequency_and_channel_width(frequency, current_width,
                                         openhd::DEFAULT_GND_RX_CHANNEL_WIDTH)) {
    m_console->warn("Ground bandwidth recovery could not restore {}@{}MHz",
                    frequency, current_width);
  }
  m_gnd_next_width_probe = Clock::now() + 8s;
}

void WBLink::wt_gnd_perform_channel_management() {
  if (m_profile.is_ground() && !m_settings->get_settings().wb_enable_fhss) {
    wt_gnd_perform_channel_switch_rollback_check();
    const auto prepare_request = m_management_gnd->get_prepare_request();
    if (prepare_request.has_value() &&
        prepare_request->transaction_id !=
            m_gnd_last_committed_frequency_transaction) {
      const bool valid = openhd::wb::validate_frequency_change(
          prepare_request->target_frequency_mhz,
          prepare_request->channel_width_mhz, m_broadcast_cards, m_console);
      if (valid) {
        m_gnd_last_prepared_frequency_transaction =
            prepare_request->transaction_id;
        // This PREPARE packet is the air unit's RECEIVED(new_freq, width)
        // response. Switch once on the first copy; the transaction id makes
        // the remaining copies harmless.
        m_gnd_last_committed_frequency_transaction =
            prepare_request->transaction_id;
        const int previous_frequency =
            m_gnd_curr_rx_frequency > 0
                ? m_gnd_curr_rx_frequency.load()
                : static_cast<int>(m_settings->get_settings().wb_frequency);
        const int previous_channel_width = m_gnd_curr_rx_channel_width.load();
        m_management_gnd->m_air_reported_curr_frequency =
            prepare_request->target_frequency_mhz;
        m_management_gnd->m_air_reported_curr_channel_width =
            prepare_request->channel_width_mhz;
        const bool switched = apply_frequency_and_channel_width(
            prepare_request->target_frequency_mhz,
            prepare_request->channel_width_mhz,
            openhd::DEFAULT_GND_RX_CHANNEL_WIDTH);
        if (switched) {
          m_gnd_curr_rx_frequency = prepare_request->target_frequency_mhz;
          m_gnd_curr_rx_channel_width = prepare_request->channel_width_mhz;
          if (m_gnd_pending_frequency.load() ==
              prepare_request->target_frequency_mhz) {
            m_gnd_pending_frequency = -1;
          }
          m_console->info(
              "Ground received frequency change {}: switching to {}@{}MHz",
              prepare_request->transaction_id,
              prepare_request->target_frequency_mhz,
              prepare_request->channel_width_mhz);
          gnd_note_channel_switch_attempt(
              previous_frequency, previous_channel_width,
              prepare_request->target_frequency_mhz,
              prepare_request->channel_width_mhz,
              prepare_request->transaction_id);
        } else {
          m_management_gnd->m_air_reported_curr_frequency = previous_frequency;
          m_management_gnd->m_air_reported_curr_channel_width = previous_channel_width;
          apply_frequency_and_channel_width(previous_frequency, previous_channel_width,
                                            openhd::DEFAULT_GND_RX_CHANNEL_WIDTH);
          m_console->warn(
              "Ground failed to apply received frequency change {} for "
              "{}@{}MHz",
              prepare_request->transaction_id,
              prepare_request->target_frequency_mhz,
              prepare_request->channel_width_mhz);
        }
      }
    }

    // If all five RECEIVED packets were lost, air will nevertheless change
    // channel. Once the old management link disappears, follow the target that
    // QOpenHD armed locally on ground.
    const int pending_frequency = m_gnd_pending_frequency.load();
    const int pending_since_ms = m_gnd_pending_frequency_since_ms.load();
    const int now_ms = openhd::util::steady_clock_time_epoch_ms();
    const int last_management_packet_ts_ms =
        m_management_gnd ? m_management_gnd->get_last_received_packet_ts_ms()
                         : 0;
    if (pending_frequency > 0 && pending_since_ms > 0) {
      const int request_age_ms = now_ms - pending_since_ms;
      const int management_age_ms = now_ms - last_management_packet_ts_ms;
      if (request_age_ms >= 500 && management_age_ms >= 1200) {
        const int previous_frequency =
            m_gnd_curr_rx_frequency > 0
                ? m_gnd_curr_rx_frequency.load()
                : static_cast<int>(m_settings->get_settings().wb_frequency);
        const int previous_channel_width = m_gnd_curr_rx_channel_width.load();
        const int pending_width = m_gnd_pending_channel_width.load();
        m_console->warn(
            "No RECEIVED frequency response and old link disappeared; "
            "assuming air switched to {}@{}MHz",
            pending_frequency, pending_width);
        m_management_gnd->m_air_reported_curr_frequency = pending_frequency;
        m_management_gnd->m_air_reported_curr_channel_width = pending_width;
        const bool switched = apply_frequency_and_channel_width(
            pending_frequency, pending_width,
            openhd::DEFAULT_GND_RX_CHANNEL_WIDTH);
        if (switched) {
          m_gnd_curr_rx_frequency = pending_frequency;
          m_gnd_curr_rx_channel_width = pending_width;
          m_gnd_pending_frequency = -1;
          gnd_note_channel_switch_attempt(
              previous_frequency, previous_channel_width, pending_frequency,
              pending_width);
        }
      } else if (request_age_ms >= 1500 &&
                 now_ms - m_gnd_last_no_received_warning_ms.load() >= 1500) {
        m_gnd_last_no_received_warning_ms = now_ms;
        m_console->warn(
            "No RECEIVED response yet for {}@{}MHz; link is still alive, "
            "retrying the request",
            pending_frequency, m_gnd_pending_channel_width.load());
        m_management_gnd->retry_frequency_change(
            pending_frequency, m_gnd_pending_channel_width.load());
      }
    }
    const int elapsed_since_last_management_ms =
        openhd::util::steady_clock_time_epoch_ms() -
        last_management_packet_ts_ms;
    const bool management_is_fresh =
        last_management_packet_ts_ms > 0 &&
        elapsed_since_last_management_ms <=
            static_cast<int>(GND_SWITCH_ROLLBACK_TIMEOUT.count());
    // Ground: Listen on the channel width the air reports (always works due to
    // management always on 20Mhz) And switch "up" to 40Mhz if needed
    // AND retain legacy support for air units that only announce frequency.
    // New air units use the five-packet RECEIVED exchange above.
    const int air_reported_channel_width =
        m_management_gnd->m_air_reported_curr_channel_width;
    const int air_reported_frequency =
        m_management_gnd->m_air_reported_curr_frequency;
    if (management_is_fresh &&
        (air_reported_channel_width == 10 || air_reported_channel_width == 20 ||
         air_reported_channel_width == 40) &&
        air_reported_frequency > 100) {
      if (m_gnd_curr_rx_channel_width != air_reported_channel_width ||
          m_gnd_curr_rx_frequency != air_reported_frequency) {
        const int previous_frequency =
            m_gnd_curr_rx_frequency > 0
                ? m_gnd_curr_rx_frequency.load()
                : static_cast<int>(m_settings->get_settings().wb_frequency);
        const int previous_channel_width = m_gnd_curr_rx_channel_width.load();
        m_console->debug("m_gnd_curr_rx_frequency: {}",
                         m_gnd_curr_rx_frequency.load());
        m_console->debug("air_reported_frequency: {}", air_reported_frequency);
        m_console->debug("air_reported_channel_width: {}",
                         air_reported_channel_width);
        const bool switched =
            apply_frequency_and_channel_width(air_reported_frequency,
                                              air_reported_channel_width, 20);
        if (switched) {
          m_gnd_curr_rx_frequency = air_reported_frequency;
          m_gnd_curr_rx_channel_width = air_reported_channel_width;
          if (m_gnd_pending_frequency.load() == air_reported_frequency) {
            m_gnd_pending_frequency = -1;
          }
          gnd_note_channel_switch_attempt(previous_frequency,
                                          previous_channel_width,
                                          air_reported_frequency,
                                          air_reported_channel_width);
        }
      }
    }
    wt_gnd_recover_channel_width();
  }
}

void WBLink::set_fatal_error_callback(std::function<void()> callback) {
  std::lock_guard<std::mutex> lock(m_fatal_error_callback_mutex);
  m_fatal_error_callback = std::move(callback);
}

bool WBLink::restart_after_card_replug(
    std::vector<WiFiCard> broadcast_cards) {
  std::lock_guard<std::mutex> lock(m_radio_restart_mutex);
  if (broadcast_cards.empty() ||
      broadcast_cards.size() != m_broadcast_cards.size()) {
    m_console->warn("WB restart needs {} card(s), found {}",
                    m_broadcast_cards.size(), broadcast_cards.size());
    return false;
  }
  if (!m_wb_txrx || m_wb_txrx->uses_devourer() !=
                        openhd::wb::use_devourer_backend(broadcast_cards)) {
    m_console->warn("WB restart rejected a radio backend change");
    return false;
  }
  for (std::size_t i = 0; i < broadcast_cards.size(); ++i) {
    const auto& expected = m_broadcast_cards[i];
    const auto& found = broadcast_cards[i];
    if (!wifi_card_matches_recovery(expected, found) ||
        (!expected.devourer_wb_enabled &&
         found.device_name != expected.device_name)) {
      m_console->warn("WB restart card mismatch: expected {} ({}) got {} ({})",
                      expected.device_name, expected.mac, found.device_name,
                      found.mac);
      return false;
    }
  }
  m_work_thread_run = false;
  if (m_work_thread && m_work_thread->joinable()) m_work_thread->join();
  m_broadcast_cards = broadcast_cards;
  std::vector<wifibroadcast::WifiCard> runtime_cards;
  runtime_cards.reserve(broadcast_cards.size());
  for (const auto& card : broadcast_cards) {
    if (card.type == WiFiCardType::OPENHD_EMULATED) {
      runtime_cards.push_back(
          wifibroadcast::create_card_emulate(m_profile.is_air));
    } else {
      const int wb_type =
          card.type == WiFiCardType::OPENHD_RTL_88X2AU ? 1 : 0;
      runtime_cards.push_back(
          wifibroadcast::WifiCard{card.device_name, wb_type});
    }
  }
  if (!m_wb_txrx ||
      !m_wb_txrx->restart_interfaces(std::move(runtime_cards))) {
    return false;
  }
  apply_frequency_and_channel_width_from_settings();
  apply_txpower();
  re_enable_injection_unless_user_passive_mode_enabled();
  m_pending_rc_channel_width = 0;
  m_work_thread_run = true;
  m_work_thread = std::make_unique<std::thread>(&WBLink::loop_do_work, this);
  m_wifi_card_error_has_been_handled = false;
  m_radio_available = true;
  m_console->info("Wifibroadcast radio runtime rejoined");
  return true;
}

void WBLink::wt_air_perform_frequency_retry() {
  if (!m_profile.is_air || !m_management_air ||
      m_settings->get_settings().wb_enable_fhss) {
    return;
  }
  const auto retry = m_management_air->get_ground_retry_request();
  if (!retry.has_value() ||
      retry->transaction_id == m_air_last_frequency_retry_transaction) {
    return;
  }
  m_air_last_frequency_retry_transaction = retry->transaction_id;
  if (request_set_frequency(retry->target_frequency_mhz)) {
    m_console->warn("Air accepted ground retry {} for {}@{}MHz",
                    retry->transaction_id, retry->target_frequency_mhz,
                    retry->channel_width_mhz);
  } else {
    m_console->warn("Air rejected ground retry {} for {}@{}MHz",
                    retry->transaction_id, retry->target_frequency_mhz,
                    retry->channel_width_mhz);
  }
}

bool WBLink::adaptive_channel_supported() const {
  return m_profile.is_air && m_wb_txrx && m_wb_txrx->uses_devourer() &&
         m_broadcast_cards.size() >= 2 &&
         m_broadcast_cards[0].devourer_wb_enabled &&
         m_broadcast_cards[1].devourer_wb_enabled;
}

std::vector<int> WBLink::devourer_fhss_channels() const {
  const auto settings = m_settings->snapshot();
  const int width = m_profile.is_air
                        ? static_cast<int>(settings.wb_air_tx_channel_width)
                        : m_gnd_curr_rx_channel_width.load();
  if (settings.wb_frequency < 3000) {
    // HT40 FastRetune retains its +/- primary position, so use only channels
    // with the same HT40+ orientation in that mode.
    return width == 40 ? std::vector<int>{2412, 2452}
                       : std::vector<int>{2412, 2437, 2462};
  }
  return width == 40 ? std::vector<int>{5745, 5785, 5825}
                     : std::vector<int>{5700, 5745, 5785, 5825};
}

void WBLink::wt_manage_devourer_fhss() {
  if (!m_wb_txrx || !m_wb_txrx->uses_devourer()) return;
  const auto settings = m_settings->snapshot();

  if (!settings.wb_enable_fhss) {
    if (m_devourer_fhss_running) {
      m_wb_txrx->stop_devourer_fhss();
      m_devourer_fhss_running = false;
      const int width = m_profile.is_air
                            ? static_cast<int>(settings.wb_air_tx_channel_width)
                            : m_gnd_curr_rx_channel_width.load();
      m_wb_txrx->set_devourer_channel(settings.wb_frequency, width);
      m_console->warn("Devourer FHSS stopped");
    }
    return;
  }
  m_devourer_fhss_wait_logged = false;
  if (m_devourer_fhss_running) {
    const auto status = m_wb_txrx->get_devourer_fhss_status();
    if (status.has_value()) {
      static auto last_log_tp = std::chrono::steady_clock::now();
      static auto last_state = status->state;
      const auto now = std::chrono::steady_clock::now();
      if (status->state != last_state ||
          now - last_log_tp >= std::chrono::seconds(5)) {
        last_state = status->state;
        last_log_tp = now;
        const char* state_str = "Disabled";
        if (status->state == WBTxRx::DevourerFhssState::Authority)
          state_str = "Authority (Hopping)";
        else if (status->state == WBTxRx::DevourerFhssState::Acquiring)
          state_str = "Acquiring (Scanning)";
        else if (status->state == WBTxRx::DevourerFhssState::Tracking)
          state_str = "Tracking (Locked)";
        else if (status->state == WBTxRx::DevourerFhssState::Lost)
          state_str = "Lost";
        m_console->warn(
            "FHSS [{}] slot:{} ch:{} markers:{} retunes:{} reacquisitions:{} "
            "last_marker_age:{}ms phase_err:{}us",
            state_str, status->slot, status->channel, status->markers,
            status->retunes, status->reacquisitions,
            status->last_marker_age_ms, status->phase_error_us);
      }
    }
    return;
  }

  const int width = m_profile.is_air
                        ? static_cast<int>(settings.wb_air_tx_channel_width)
                        : m_gnd_curr_rx_channel_width.load();
  const auto role = m_profile.is_air ? WBTxRx::DevourerFhssRole::Authority
                                     : WBTxRx::DevourerFhssRole::Follower;
  if (!m_wb_txrx->start_devourer_fhss(
          role, devourer_fhss_channels(), width,
          static_cast<uint32_t>(settings.wb_fhss_slot_ms),
          m_devourer_fhss_key)) {
    m_console->error("Could not start Devourer FHSS session");
    return;
  }
  m_devourer_fhss_running = true;
  m_console->warn("Devourer FHSS started as {} ({}ms slots)",
                  m_profile.is_air ? "authority" : "follower",
                  settings.wb_fhss_slot_ms);
}

void WBLink::reset_adaptive_channel_selection() {
  std::lock_guard<std::mutex> lock(m_adaptive_channel_mutex);
  m_adaptive_channel_evidence.clear();
  m_adaptive_channel_candidates.clear();
  m_adaptive_channel_candidate_index = 0;
  m_adaptive_recommended_frequency = -1;
  m_adaptive_recommendation_streak = 0;
  m_adaptive_last_sample_tp = std::chrono::steady_clock::now();
}

void WBLink::wt_air_perform_adaptive_channel_selection() {
  if (!adaptive_channel_supported() ||
      m_settings->get_settings().wb_enable_fhss ||
      !m_settings->get_settings().wb_enable_adaptive_channel ||
      m_adaptive_air_switch_state.active ||
      m_adaptive_pending_target.load() > 0) {
    return;
  }
  std::lock_guard<std::mutex> adaptive_lock(m_adaptive_channel_mutex);
  const auto now = std::chrono::steady_clock::now();
  if (now - m_adaptive_last_sample_tp < ADAPTIVE_SAMPLE_INTERVAL) return;
  {
    std::lock_guard<std::mutex> lock(m_work_item_queue_mutex);
    if (!m_work_item_queue.empty()) return;
  }

  const auto settings = m_settings->snapshot();
  const int home_frequency = settings.wb_frequency;
  const int channel_width = settings.wb_air_tx_channel_width;
  if (m_adaptive_channel_candidates.empty()) {
    std::vector<int> proposed;
    if (home_frequency < 3000) {
      // Three non-overlapping 2.4GHz channels keep a complete survey short.
      proposed = {2412, 2437, 2462};
    } else {
      for (const auto& channel : openhd::get_openhd_channels_1_to_7()) {
        proposed.push_back(static_cast<int>(channel.frequency));
      }
    }
    proposed.push_back(home_frequency);
    for (const int frequency : proposed) {
      if (std::find(m_adaptive_channel_candidates.begin(),
                    m_adaptive_channel_candidates.end(),
                    frequency) != m_adaptive_channel_candidates.end()) {
        continue;
      }
      if (wifi_card_supports_frequency_channel_width(
              m_broadcast_cards[0], frequency, channel_width) &&
          wifi_card_supports_frequency_channel_width(
              m_broadcast_cards[1], frequency, channel_width)) {
        m_adaptive_channel_candidates.push_back(frequency);
      }
    }
    if (m_adaptive_channel_candidates.size() < 2) {
      m_console->warn(
          "Adaptive channel selection has no alternative channel supported "
          "by both Air radios");
      m_adaptive_last_sample_tp = now;
      return;
    }
  }

  const int sample_frequency =
      m_adaptive_channel_candidates[m_adaptive_channel_candidate_index];
  if (!m_wb_txrx->set_devourer_card_channel(1, sample_frequency,
                                             channel_width)) {
    m_console->warn("Adaptive scout could not tune card 1 to {}MHz",
                    sample_frequency);
    m_adaptive_last_sample_tp = now;
    return;
  }
  // Discard counters accumulated while tuning, then measure a bounded window.
  (void)m_wb_txrx->get_devourer_quality_snapshot(1);
  std::this_thread::sleep_for(ADAPTIVE_SAMPLE_DWELL);
  const auto sample = m_wb_txrx->get_devourer_quality_snapshot(1);
  const bool restored = m_wb_txrx->set_devourer_card_channel(
      1, home_frequency, channel_width);
  if (!restored) {
    m_console->error("Adaptive scout could not return card 1 to {}MHz",
                     home_frequency);
  }
  m_adaptive_last_sample_tp = std::chrono::steady_clock::now();
  if (sample && sample->energy_valid) {
    auto& evidence = m_adaptive_channel_evidence[sample_frequency];
    evidence.false_alarm_average =
        evidence.samples == 0
            ? sample->false_alarms
            : (evidence.false_alarm_average * 3 + sample->false_alarms * 2) /
                  5;
    ++evidence.samples;
    m_console->debug("Adaptive scout {}MHz: false alarms {} (sample {})",
                     sample_frequency, sample->false_alarms,
                     evidence.samples);
  }

  ++m_adaptive_channel_candidate_index;
  if (m_adaptive_channel_candidate_index <
      m_adaptive_channel_candidates.size()) {
    return;
  }
  m_adaptive_channel_candidate_index = 0;

  const auto home_it = m_adaptive_channel_evidence.find(home_frequency);
  if (home_it == m_adaptive_channel_evidence.end() ||
      home_it->second.samples < 2) {
    return;
  }
  const uint64_t home_average = home_it->second.false_alarm_average;
  int best_frequency = home_frequency;
  uint64_t best_average = home_average;
  for (const int frequency : m_adaptive_channel_candidates) {
    const auto it = m_adaptive_channel_evidence.find(frequency);
    if (it == m_adaptive_channel_evidence.end() || it->second.samples < 2) {
      continue;
    }
    const uint64_t average = it->second.false_alarm_average;
    if (average < best_average) {
      best_average = average;
      best_frequency = frequency;
    }
  }

  // Require meaningful current interference and a 35% improvement with an
  // absolute margin. Two complete survey rounds must agree before migration.
  const bool materially_better =
      best_frequency != home_frequency && home_average >= 20 &&
      best_average + 20 <= home_average &&
      best_average * 100 <= home_average * 65;
  if (!materially_better) {
    m_adaptive_recommended_frequency = -1;
    m_adaptive_recommendation_streak = 0;
    return;
  }
  if (m_adaptive_recommended_frequency == best_frequency) {
    ++m_adaptive_recommendation_streak;
  } else {
    m_adaptive_recommended_frequency = best_frequency;
    m_adaptive_recommendation_streak = 1;
  }
  if (m_adaptive_recommendation_streak < 2 ||
      now - m_adaptive_last_switch_tp < ADAPTIVE_SWITCH_COOLDOWN) {
    return;
  }

  m_console->info(
      "Adaptive channel recommends {}MHz (false alarms {} vs {} on {}MHz)",
      best_frequency, best_average, home_average, home_frequency);
  m_adaptive_pending_previous = home_frequency;
  m_adaptive_pending_target = best_frequency;
  if (!request_set_frequency(best_frequency)) {
    m_adaptive_pending_previous = -1;
    m_adaptive_pending_target = -1;
  }
}

void WBLink::wt_air_check_adaptive_channel_switch() {
  if (!m_adaptive_air_switch_state.active) return;
  const auto rx_stats = m_wb_txrx->get_rx_stats();
  if (rx_stats.count_p_valid >
      m_adaptive_air_switch_state.baseline_count_p_valid) {
    m_console->info("Adaptive switch to {}MHz confirmed by uplink traffic",
                    m_adaptive_air_switch_state.attempted_frequency);
    m_adaptive_air_switch_state.active = false;
    return;
  }
  if (std::chrono::steady_clock::now() -
          m_adaptive_air_switch_state.switch_tp <
      GND_SWITCH_ROLLBACK_TIMEOUT) {
    return;
  }
  const int previous = m_adaptive_air_switch_state.previous_frequency;
  m_console->warn(
      "No uplink traffic after adaptive switch; returning Air to {}MHz",
      previous);
  if (request_set_frequency(previous)) {
    m_adaptive_air_switch_state.active = false;
  } else {
    m_console->error("Could not schedule adaptive rollback to {}MHz", previous);
  }
}

void WBLink::re_enable_injection_unless_user_passive_mode_enabled() {
  bool enable_passive_mode = false;
  if (m_profile.is_ground() &&
      m_settings->get_settings().wb_enable_listen_only_mode) {
    enable_passive_mode = true;
  }
  if (m_profile.is_air &&
      m_rc_tx_mode_override.load() ==
          static_cast<int>(openhd::wb::RCChannelHelper::TxMode::OFF)) {
    enable_passive_mode = true;
  }
  m_wb_txrx->set_passive_mode(enable_passive_mode);
}

void WBLink::wt_perform_air_hotspot_after_timeout() {
  if (!m_profile.is_air) return;
  // If we are armed, we never go into hs mode
  if (openhd::ArmingStateHelper::instance().is_currently_armed()) {
    // Reset timeout
    m_hs_timeout = std::chrono::steady_clock::now();
  }
}

int WBLink::get_max_fec_block_size() {
  const int tmp = m_settings->get_settings().wb_max_fec_block_size;
  if (tmp < 0) {
    return m_recommended_max_fec_blk_size_for_this_platform;
  }
  if (tmp > 128) {
    m_console->warn("Invalid blk size");
    return 20;
  }
  return tmp;
}

void WBLink::on_wifi_card_fatal_error() {
  if (m_wifi_card_error_has_been_handled.exchange(true)) return;
  m_radio_available = false;
  if (m_wb_txrx) m_wb_txrx->set_passive_mode(true);
  m_console->error("on_wifi_card_fatal_error");
  // A transport failure must never terminate the camera, encoder, telemetry,
  // or other active transports. MultiLink continues forwarding through its
  // remaining endpoints. WB restart/re-probe is intentionally performed by a
  // higher-level supervisor rather than from this WBTxRx worker callback.
  m_console->error(
      "Wifibroadcast card disconnected; keeping OpenHD and other links alive");
  // Invoke while holding the callback mutex so clearing the callback during
  // OHDInterface teardown also waits for an already-running notification.
  std::lock_guard<std::mutex> lock(m_fatal_error_callback_mutex);
  if (m_fatal_error_callback) m_fatal_error_callback();
}

void WBLink::wt_perform_update_thermal_protection() {
  if (!OHDPlatform::instance().is_x20()) {
    if (complainOnce = 0) {
      m_console->debug("thermal_protection, function started");
      complainOnce = 1;
    }
    return;
  }
  if (OHDFilesystemUtil::exists(std::string(getConfigBasePath()) +
                                "disable_thermal_limits.txt")) {
    m_thermal_protection_level = THERMAL_PROTECTION_NONE;
    return;
  }
  auto temp = openhd::x20_read_rtl8812au_thermal_sensor_degree();
  if (temp <= 0) {
    m_thermal_protection_level = THERMAL_PROTECTION_NONE;
    return;
  }
  static auto THERMAL_LIMIT_VIDEO_REDUCED = 85;
  static auto THERMAL_LIMIT_VIDEO_OFF = 95;
  uint8_t new_thermal_protection_level;
  if (temp >= THERMAL_LIMIT_VIDEO_OFF) {
    // >=X degree, disable video
    new_thermal_protection_level = THERMAL_PROTECTION_VIDEO_DISABLED;
  } else if (temp >= THERMAL_LIMIT_VIDEO_REDUCED) {
    //  >=X degree, throttle video
    new_thermal_protection_level = THERMAL_PROTECTION_RATE_REDUCED;
  } else {  // no thermal protection
    new_thermal_protection_level = THERMAL_PROTECTION_NONE;
  }
  if (new_thermal_protection_level > m_thermal_protection_level) {
    // apply immediately
    m_thermal_protection_level = new_thermal_protection_level;
    m_thermal_protection_enable_tp = std::chrono::steady_clock::now();
  } else if (new_thermal_protection_level < m_thermal_protection_level) {
    const auto elapsed_since_thermal_protection_enabled =
        std::chrono::steady_clock::now() - m_thermal_protection_enable_tp;
    // Every time some type of thermal protection is activated, it stays active
    // for at least X seconds to avoid oscillating
    if (elapsed_since_thermal_protection_enabled < std::chrono::seconds(10)) {
      return;
    }
    if (m_thermal_protection_level == THERMAL_PROTECTION_VIDEO_DISABLED) {
      // When video streaming is disabled, we only re-enable it once we have
      // cooled down significantly
      if (temp <= 70) {
        m_thermal_protection_level = new_thermal_protection_level;
      }
    } else {
      m_thermal_protection_level = new_thermal_protection_level;
    }
  }
}
