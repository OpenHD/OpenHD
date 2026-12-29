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

#include "AdsbComponent.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <limits>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

#include "dump1090_export.h"
#include "openhd_util.h"
#include <spdlog/spdlog.h>

namespace {

// SBS/BaseStation messages are positional CSV. Empty fields are significant;
// OHDUtil::split_into_substrings intentionally drops them and therefore cannot
// be used here without shifting fields such as ICAO, altitude and position.
std::vector<std::string> split_sbs_fields(const std::string& line) {
  std::vector<std::string> fields;
  std::string field;
  fields.reserve(23);
  for (const char character : line) {
    if (character == ',') {
      fields.push_back(field);
      field.clear();
    } else {
      field.push_back(character);
    }
  }
  fields.push_back(field);
  return fields;
}

}  // namespace

AdsbComponent::AdsbComponent(uint8_t parent_sys_id)
    : MavlinkComponent(parent_sys_id, MAV_COMP_ID_ADSB),
      m_console(openhd::log::create_or_get("ADSB")) {
  m_process_thread = std::thread(&AdsbComponent::process_runner, this);
  m_tcp_thread = std::thread(&AdsbComponent::tcp_client_runner, this);
}

AdsbComponent::~AdsbComponent() {
  m_terminate = true;
  dump1090_request_stop();
  if (m_process_thread.joinable()) {
    m_process_thread.join();
  }
  if (m_tcp_thread.joinable()) {
    m_tcp_thread.join();
  }
}

void AdsbComponent::process_runner() {
  while (!m_terminate) {
    m_console->info("Starting built-in dump1090 receiver...");
    char program[] = "built_in_dump1090";
    char net[] = "--net";
    char port_option[] = "--net-sbs-port";
    char port[] = "30003";
    char quiet[] = "--quiet";
    char* argv[] = {program, net, port_option, port, quiet, nullptr};
    const int result = dump1090_main(5, argv);
    m_console->info("Built-in dump1090 exited with code {}", result);

    if (m_terminate) break;
    if (!wait_for_retry()) break;
  }
}

bool AdsbComponent::wait_for_retry() const {
  for (int i = 0; i < 50 && !m_terminate; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return !m_terminate;
}

void AdsbComponent::tcp_client_runner() {
  while (!m_terminate) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
      if (!wait_for_retry()) break;
      continue;
    }

    struct sockaddr_in serv_addr;
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(30003);
    if (inet_pton(AF_INET, "127.0.0.1", &serv_addr.sin_addr) <= 0) {
      close(sock);
      if (!wait_for_retry()) break;
      continue;
    }

    if (connect(sock, (struct sockaddr*)&serv_addr, sizeof(serv_addr)) < 0) {
      close(sock);
      if (!wait_for_retry()) break;
      continue;
    }

    m_console->info("Connected to dump1090 on 127.0.0.1:30003");

    // Timeout so we can check m_terminate
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof tv);

    std::string buffer = "";
    char recv_buf[1024];

    while (!m_terminate) {
      int bytes_read = recv(sock, recv_buf, sizeof(recv_buf) - 1, 0);
      if (bytes_read < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        break; // Error or disconnect
      } else if (bytes_read == 0) {
        break; // Disconnect
      }

      recv_buf[bytes_read] = '\0';
      buffer += recv_buf;

      size_t pos;
      while ((pos = buffer.find('\n')) != std::string::npos) {
        std::string line = buffer.substr(0, pos);
        OHDUtil::trim(line);
        buffer.erase(0, pos + 1);

        if (line.empty()) continue;

        // Parse SBS format
        // Example: MSG,3,111,11111,392B74,111111,2023/10/11,12:00:00.000,2023/10/11,12:00:00.000,,40000,,,48.0,-122.0,,,,,,0
        auto parts = split_sbs_fields(line);
        if (parts.size() >= 22 && parts[0] == "MSG") {
          std::string msg_type = parts[1];
          std::string hex_id = parts[4];

          uint32_t icao = 0;
          try {
            size_t parsed_characters = 0;
            const auto parsed = std::stoul(hex_id, &parsed_characters, 16);
            if (parsed_characters != hex_id.size() || parsed > 0xFFFFFFUL) {
              continue;
            }
            icao = static_cast<uint32_t>(parsed);
          } catch (...) {
            continue;
          }

          std::lock_guard<std::mutex> lock(m_adsb_mutex);
          if (m_adsb_vehicles.find(icao) == m_adsb_vehicles.end()) {
            mavlink_adsb_vehicle_t v{};
            v.ICAO_address = icao;
            // set empty callsign
            memset(v.callsign, 0, sizeof(v.callsign));
            v.altitude_type = ADSB_ALTITUDE_TYPE_PRESSURE_QNH;
            v.emitter_type = ADSB_EMITTER_TYPE_NO_INFO;
            v.flags = 0;
            m_adsb_vehicles[icao] = v;
          }

          mavlink_adsb_vehicle_t& v = m_adsb_vehicles[icao];
          m_last_seen[icao] = std::chrono::steady_clock::now();
          if (parts.size() > 22) {
            auto signal_opt = OHDUtil::string_to_float(parts[22]);
            if (signal_opt) m_signal_dbfs[icao] = signal_opt.value();
          }

          if (msg_type == "1") {
            // MSG,1 - Callsign
            std::string callsign = parts[10];
            OHDUtil::trim(callsign);
            if (!callsign.empty()) {
              memset(v.callsign, 0, sizeof(v.callsign));
              strncpy(v.callsign, callsign.c_str(), sizeof(v.callsign) - 1);
              v.flags |= ADSB_FLAGS_VALID_CALLSIGN;
            }
          } else if (msg_type == "3") {
            // MSG,3 - Airborne Position
            auto alt_opt = OHDUtil::string_to_int(parts[11]);
            auto lat_opt = OHDUtil::string_to_float(parts[14]);
            auto lon_opt = OHDUtil::string_to_float(parts[15]);

            if (alt_opt) {
              const auto altitude_mm = static_cast<int64_t>(alt_opt.value()) * 3048 / 10;
              v.altitude = static_cast<int32_t>(std::clamp<int64_t>(
                  altitude_mm, std::numeric_limits<int32_t>::min(),
                  std::numeric_limits<int32_t>::max()));
              v.flags |= ADSB_FLAGS_VALID_ALTITUDE;
            }
            if (lat_opt && lon_opt && lat_opt.value() >= -90.0f &&
                lat_opt.value() <= 90.0f && lon_opt.value() >= -180.0f &&
                lon_opt.value() <= 180.0f) {
              v.lat = static_cast<int32_t>(lat_opt.value() * 1e7);
              v.lon = static_cast<int32_t>(lon_opt.value() * 1e7);
              v.flags |= ADSB_FLAGS_VALID_COORDS;
            }
          } else if (msg_type == "4") {
            // MSG,4 - Airborne Velocity
            auto speed_opt = OHDUtil::string_to_float(parts[12]); // knots
            auto track_opt = OHDUtil::string_to_float(parts[13]); // heading
            auto vert_rate_opt = OHDUtil::string_to_float(parts[16]); // ft/min

            if (speed_opt && speed_opt.value() >= 0.0f) {
              v.hor_velocity = static_cast<uint16_t>(std::clamp(
                  speed_opt.value() * 51.4444f, 0.0f,
                  static_cast<float>(std::numeric_limits<uint16_t>::max())));
              v.flags |= ADSB_FLAGS_VALID_VELOCITY;
            }
            if (track_opt && track_opt.value() >= 0.0f &&
                track_opt.value() < 360.0f) {
              v.heading = static_cast<uint16_t>(track_opt.value() * 100.0f);
              v.flags |= ADSB_FLAGS_VALID_HEADING;
            }
            if (vert_rate_opt) {
              v.ver_velocity = static_cast<int16_t>(std::clamp(
                  vert_rate_opt.value() * 0.508f,
                  static_cast<float>(std::numeric_limits<int16_t>::min()),
                  static_cast<float>(std::numeric_limits<int16_t>::max())));
              // Note: openhd might use negative for up/down depending on conventions but we leave it as parsed,
              // dump1090 gives + for up, mavlink ADSB_VEHICLE ver_velocity positive is UP.
            }
          }
        }
      }
    }

    m_console->info("Disconnected from dump1090, retrying...");
    close(sock);
  }
}

std::vector<MavlinkMessage> AdsbComponent::generate_mavlink_messages() {
  std::vector<MavlinkMessage> res;

  std::lock_guard<std::mutex> lock(m_adsb_mutex);
  const auto stale_before =
      std::chrono::steady_clock::now() - std::chrono::seconds(15);
  for (auto it = m_last_seen.begin(); it != m_last_seen.end();) {
    if (it->second < stale_before) {
      m_adsb_vehicles.erase(it->first);
      m_signal_dbfs.erase(it->first);
      it = m_last_seen.erase(it);
    } else {
      ++it;
    }
  }
  for (const auto& pair : m_adsb_vehicles) {
    MavlinkMessage msg;
    auto vehicle = pair.second;
    const auto signal = m_signal_dbfs.find(pair.first);
    if (signal != m_signal_dbfs.end()) {
      // Private OpenHD extension: an otherwise-invalid squawk carries signed
      // RSSI*100 while bit 15 marks the extension for QOpenHD.
      constexpr uint16_t kOpenHdRssiFlag = 1U << 15;
      const int encoded = static_cast<int>(std::lround((signal->second + 100.0f) * 100.0f));
      vehicle.squawk = static_cast<uint16_t>(std::clamp(encoded, 0, 10000));
      vehicle.flags |= kOpenHdRssiFlag;
    }
    mavlink_msg_adsb_vehicle_encode(m_sys_id, m_comp_id, &msg.m, &vehicle);
    res.push_back(msg);
  }

  return res;
}

std::vector<MavlinkMessage> AdsbComponent::process_mavlink_messages(
    const std::vector<MavlinkMessage>& messages) {
  return {};
}
