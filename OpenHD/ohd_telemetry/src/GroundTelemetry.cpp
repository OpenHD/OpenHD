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

#include "GroundTelemetry.h"
#include "video_feedback_uart.h"

#include "endpoints/SerialPortDiscovery.h"

#include "openhd_secondary_telemetry.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>

#include "mav_helper.h"
#include "openhd_telemetry_recorder.h"
#include "openhd_spdlog.h"
#include "openhd_temporary_air_or_ground.h"
#include "openhd_util.h"
#include "openhd_util_time.h"
#include "internal/AdsbComponent.h"

#include "battery/parameters.h"

namespace {

void record_mavlink_messages(const std::vector<MavlinkMessage>& messages,
                             const std::string& direction,
                             const std::string& source,
                             const std::string& destination) {
  auto& recorder = openhd::TelemetryRecorder::instance();
  for (const auto& msg : messages) {
    const mavlink_message_t& mav_msg = msg.m;
    const auto* payload =
        reinterpret_cast<const uint8_t*>(_MAV_PAYLOAD(&mav_msg));
    recorder.record_mavlink_message(direction, source, destination,
                                    mav_msg.sysid, mav_msg.compid,
                                    mav_msg.msgid, mav_msg.seq, payload,
                                    mav_msg.len);
  }
}

}  // namespace

GroundTelemetry::GroundTelemetry(bool ignoreSerial)
    : MavlinkSystem(OHD_SYS_ID_GROUND), m_ignoreSerial(ignoreSerial) {
  m_console = openhd::log::create_or_get("ground_tele");
  assert(m_console);
  m_gnd_settings =
      std::make_unique<openhd::telemetry::ground::SettingsHolder>();
  openhd::TelemetryRecorder::instance().set_enabled(
      m_gnd_settings->get_settings().telemetry_logging_enabled);
  m_endpoint_tracker = std::make_unique<SerialEndpointManager>();
  m_openhd_uart_serial = std::make_unique<SerialEndpointManager>();
  m_gcs_endpoint = std::make_unique<UDPEndpoint>(
      "GroundStationUDP", OHD_GROUND_CLIENT_UDP_PORT_OUT,
      OHD_GROUND_CLIENT_UDP_PORT_IN,
      // We send data to localhost::14550 and any other external device IPs
      "127.0.0.1",
      // and we accept udp data from anybody on 14551
      "0.0.0.0");
  m_gcs_endpoint->registerCallback(
      [this](std::vector<MavlinkMessage> messages) {
        on_messages_ground_station_clients(messages);
      });
  m_tcp_server = std::make_unique<TCPEndpoint>(
      openhd::TCPServer::Config{TCPEndpoint::DEFAULT_PORT});  // 1445
  // m_tcp_server= nullptr;
  if (m_tcp_server) {
    m_tcp_server->registerCallback(
        [this](std::vector<MavlinkMessage> messages) {
          on_messages_ground_station_clients(messages);
        });
  }
  m_ohd_main_component = std::make_shared<OHDMainComponent>(_sys_id, false);
  m_ohd_main_component->set_fc_sys_id(
      static_cast<uint8_t>(m_gnd_settings->get_settings().fc_sys_id));
  m_components.push_back(m_ohd_main_component);
#ifdef OPENHD_TELEMETRY_SDL_FOR_JOYSTICK_FOUND
  if (m_gnd_settings->get_settings().enable_rc_over_joystick) {
    enable_joystick();
  } else {
    m_console->info("Joystick disabled");
  }
#else
  m_console->info("No Joystick support");
#endif
  //
  // NOTE: We don't call set ready yet, since we have to wait until other
  // modules have provided all their parameters.
  m_generic_mavlink_param_provider = std::make_shared<XMavlinkParamProvider>(
      _sys_id, MAV_COMP_ID_ONBOARD_COMPUTER);
  m_generic_mavlink_param_provider->add_params(get_all_settings());
  m_components.push_back(m_generic_mavlink_param_provider);
  m_adsb_enabled_requested.store(
      m_gnd_settings->get_settings().adsb_enable, std::memory_order_relaxed);
  if (m_adsb_enabled_requested.load(std::memory_order_relaxed)) {
    m_adsb_component = std::make_shared<AdsbComponent>(_sys_id);
    m_components.push_back(m_adsb_component);
  }
  if (m_ignoreSerial) {
    m_console->info("Serial setup disabled by CLI");
  } else {
    setup_uart();
    setup_openhd_uart_telemetry();
  }
  openhd::ExternalDeviceManager::instance().register_listener(
      [this](openhd::ExternalDevice external_device, bool connected) {
        if (!external_device.discovered_by_mavlink_tcp_server) {
          if (connected) {
            add_external_ground_station_ip(external_device);
          } else {
            remove_external_ground_station_ip(external_device);
          }
        }
      });
  openhd::LinkActionHandler::instance().register_relay_bitrate_report([this](int kbits) {
    mavlink_data96_t payload{};
    payload.type = 0x52; payload.len = 12;
    std::memcpy(payload.data, "OHBR", 4); payload.data[4] = 1;
    for (unsigned i=0;i<4;++i) payload.data[8+i] = (uint32_t(kbits) >> (8*i)) & 255;
    MavlinkMessage message;
    mavlink_msg_data96_encode(OHD_SYS_ID_GROUND, MAV_COMP_ID_ONBOARD_COMPUTER, &message.m, &payload);
    send_messages_air_unit({message});
  });
  openhd::VideoFeedbackPort::ground().bind([this](const openhd::VideoFeedback& v) {
    if (!m_openhd_uart_serial) return false;
    auto msg = openhd::pack_video_feedback(v);
    msg.uart_priority = get_openhd_uart_priority_profile().openhd_priority;
    return m_openhd_uart_serial->try_video_feedback(msg, (v.flags & 1) || v.first == 255);
  });
  m_console->debug("Created GroundTelemetry");
}

GroundTelemetry::~GroundTelemetry() {
  openhd::VideoFeedbackPort::ground().bind(nullptr);
  openhd::LinkActionHandler::instance().register_relay_bitrate_report(nullptr);
  openhd::SecondaryTelemetryStatus::instance().set_configured("UART", false);
  // Each receiver may send through the other endpoints. Drain their
  // callbacks before destroying any destination, including tethered clients.
  if (m_link_endpoint) m_link_endpoint->registerCallback(nullptr);
  if (m_gcs_endpoint) m_gcs_endpoint->registerCallback(nullptr);
  if (m_tcp_server) m_tcp_server->registerCallback(nullptr);
  if (m_openhd_uart_serial) m_openhd_uart_serial->disable();
  if (m_endpoint_tracker) m_endpoint_tracker->disable();
  m_link_endpoint.reset();
  m_tcp_server.reset();
  m_gcs_endpoint.reset();
}

void GroundTelemetry::on_messages_air_unit(
    const std::vector<MavlinkMessage>& messages) {
  MavlinkHelpers::maybe_sync_system_time_from_gps(messages);
  record_mavlink_messages(messages, "received", "air_unit", "openhd_ground");
  // All messages we get from the Air pi (they might come from the AirPi itself
  // or the FC connected to the air pi) get forwarded straight to all the
  // client(s) connected to the ground station.
  send_messages_ground_station_clients(messages);
  // Note: No OpenHD component ever talks to another OpenHD component or the FC,
  // so we do not need to do anything else here. tracker serial out - we are
  // only interested in message(s) coming from the FC
  // 17.April: One exception - timesync
  for (const auto& msg : messages) {
    if (msg.m.sysid == OHD_SYS_ID_AIR &&
        msg.m.compid == MAV_COMP_ID_ONBOARD_COMPUTER &&
        msg.m.msgid == MAVLINK_MSG_ID_DATA96) {
      mavlink_data96_t link{};
      mavlink_msg_data96_decode(&msg.m, &link);
      if (link.type == 0x41 && link.len == 96 &&
          !std::memcmp(link.data, "OHL1", 4) && link.data[4] == 16 &&
          (link.data[5] & 0x18) == 0x18) {
        openhd::LinkActionHandler::instance().report_ascent_width(
            openhd::util::steady_clock_time_epoch_ms(), link.data[6]);
      }
    }
    if (msg.m.msgid == MAVLINK_MSG_ID_TIMESYNC) {
      m_ohd_main_component->handle_timesync_message(msg);
    }
  }
  if (m_endpoint_tracker != nullptr) {
    const auto fc_sys_id = m_gnd_settings->get_settings().fc_sys_id;
    auto msges_from_fc = filter_by_source_sys_id(messages, fc_sys_id);
    if (msges_from_fc.empty()) {
      msges_from_fc =
          filter_by_source_sys_id(messages, OHD_SYS_ID_FC_BETAFLIGHT);
    }
    if (!msges_from_fc.empty()) {
      send_messages_tracker(msges_from_fc);
    }
  }
  m_ohd_main_component->check_fc_messages_for_actions(messages);
}

void GroundTelemetry::on_messages_ground_station_clients(
    const std::vector<MavlinkMessage>& messages) {
  // debugMavlinkMessages(messages,"GSC");
  record_mavlink_messages(messages, "received", "ground_station",
                          "openhd_ground");
  //  All messages from the ground station(s) are forwarded to the air unit,
  //  unless they have a target sys id of the ohd ground unit itself
  auto [generic, local_only] =
      split_into_generic_and_local_only(messages, OHD_SYS_ID_GROUND);
  for (auto& msg_generic : generic) {
    // In general, since the uplink suffers that much from over-talking by the
    // video from the air unit, send each message twice by default - we do not
    // send much mavlink to the air unit anyway. We do this for all messages
    // unless it's a heartbeat.
    const auto msg_id = msg_generic.m.msgid;
    if (msg_id == MAVLINK_MSG_ID_HEARTBEAT) {
      msg_generic.recommended_n_injections = 1;
    } else {
      msg_generic.recommended_n_injections = 2;
    }
    // optimization: The telemetry link is quite lossy, here we help QOpenHD (or
    // anybody else) on special message(s). The link makes sure duplicates are
    // discarded
    if (msg_id == MAVLINK_MSG_ID_PARAM_EXT_SET  // Param protocol
        || msg_id == MAVLINK_MSG_ID_FILE_TRANSFER_PROTOCOL ||
        msg_id == MAVLINK_MSG_ID_PARAM_EXT_REQUEST_READ ||
        msg_id == MAVLINK_MSG_ID_PARAM_EXT_REQUEST_LIST ||
        msg_id == MAVLINK_MSG_ID_PARAM_SET ||
        msg_id == MAVLINK_MSG_ID_PARAM_REQUEST_READ ||
        msg_id == MAVLINK_MSG_ID_PARAM_REQUEST_LIST
        // command protocol
        || msg_id == MAVLINK_MSG_ID_COMMAND_LONG ||
        msg_id == MAVLINK_MSG_ID_COMMAND_INT
        // mission protocol
        || msg_id == MAVLINK_MSG_ID_MISSION_REQUEST_LIST ||
        msg_id == MAVLINK_MSG_ID_MISSION_REQUEST_INT) {
      msg_generic.recommended_n_injections = 4;
    }
  }
  send_messages_air_unit(generic);
  // OpenHD components running on the ground station don't need to talk to the
  // air unit. This is not exactly following the mavlink routing standard, but
  // saves a lot of bandwidth.
  std::lock_guard<std::mutex> guard(m_components_lock);
  for (auto& component : m_components) {
    const auto responses = component->process_mavlink_messages(messages);
    // for now, send to the ground station clients only
    send_messages_ground_station_clients(responses);
    send_messages_tracker(responses);
  }
}

void GroundTelemetry::on_messages_tracker(
    std::vector<MavlinkMessage>& messages) {
  if (messages.empty()) {
    return;
  }
  on_messages_ground_station_clients(messages);
}

void GroundTelemetry::send_messages_ground_station_clients(
    const std::vector<MavlinkMessage>& messages) {
  record_mavlink_messages(messages, "sent", "openhd_ground",
                          "ground_station");
  if (m_gcs_endpoint) {
    m_gcs_endpoint->sendMessages(messages);
  }
  if (m_tcp_server) {
    m_tcp_server->sendMessages(messages);
  }
}

void GroundTelemetry::send_messages_air_unit(
    const std::vector<MavlinkMessage>& messages) {
  // transmit via the active link we use for sending message(s) to the
  // air unit
  record_mavlink_messages(messages, "sent", "openhd_ground", "air_unit");
  if (m_link_endpoint) {
    m_link_endpoint->sendMessages(messages);
  }
  if (m_openhd_uart_serial) {
    const auto prioritized_messages = m_uart_prioritizer.sort_by_priority(
        messages, get_openhd_uart_priority_profile());
    m_openhd_uart_serial->send_messages_if_enabled(prioritized_messages);
  }
}

void GroundTelemetry::send_messages_tracker(
    const std::vector<MavlinkMessage>& messages) {
  if (!m_endpoint_tracker) {
    return;
  }
  record_mavlink_messages(messages, "sent", "openhd_ground", "tracker");
  m_endpoint_tracker->send_messages_if_enabled(messages);
}

void GroundTelemetry::loop_infinite(bool& terminate,
                                    const bool enableExtendedLogging) {
  const auto log_intervall = std::chrono::seconds(5);
  const auto loop_intervall = std::chrono::milliseconds(100);
  auto last_log = std::chrono::steady_clock::now();
  while (!terminate) {
    const auto loopBegin = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - last_log >= log_intervall) {
      last_log = std::chrono::steady_clock::now();
      // m_console->debug("GroundTelemetry::loopInfinite()");
      //  for debugging, check if any of the endpoints is not alive
      if (enableExtendedLogging && m_link_endpoint) {
        m_console->debug(m_link_endpoint->createInfo());
      }
      if (enableExtendedLogging && m_gcs_endpoint) {
        m_console->debug(m_gcs_endpoint->createInfo());
      }
    }
    // send messages to the ground station in regular intervals, includes
    // heartbeat. everything else is handled by the callbacks and their threads
    {
      // NOTE: No component from the ground station ever needs to talk to the
      // air unit / FC itself
      std::lock_guard<std::mutex> guard(m_components_lock);
      sync_adsb_component_locked();
      for (auto& component : m_components) {
        assert(component);
        const auto messages = component->generate_mavlink_messages();
        send_messages_ground_station_clients(messages);
        send_messages_tracker(messages);
        // exception: timesync
        for (const auto& msg : messages) {
          if (msg.m.msgid == MAVLINK_MSG_ID_TIMESYNC) {
            m_console->debug("Sending timesync to air");
            send_messages_air_unit({msg});
          }
        }
      }
    }
    const auto loopDelta = std::chrono::steady_clock::now() - loopBegin;
    if (loopDelta > loop_intervall) {
      // We can't keep up with the wanted loop interval
      // We can't keep up with the wanted loop interval
      m_console->debug(
          "Warning GroundTelemetry cannot keep up with the wanted loop "
          "interval. Took {}",
          openhd::util::time_readable(loopDelta));
    } else {
      const auto sleepTime = loop_intervall - loopDelta;
      // send out in X second intervals
      std::this_thread::sleep_for(loop_intervall);
    }
  }
}

void GroundTelemetry::sync_adsb_component_locked() {
  const bool enabled =
      m_adsb_enabled_requested.load(std::memory_order_relaxed);
  if (enabled && !m_adsb_component) {
    m_console->info("Enabling ADS-B telemetry broadcaster");
    m_adsb_component = std::make_shared<AdsbComponent>(_sys_id);
    m_components.push_back(m_adsb_component);
    return;
  }
  if (!enabled && m_adsb_component) {
    m_console->info("Disabling ADS-B telemetry broadcaster");
    m_components.erase(
        std::remove(m_components.begin(), m_components.end(),
                    m_adsb_component),
        m_components.end());
    m_adsb_component.reset();
  }
}

std::string GroundTelemetry::create_debug() const {
  std::stringstream ss;
  // ss<<"GT:\n";
  if (m_link_endpoint) {
    ss << m_link_endpoint->createInfo();
  }
  if (m_gcs_endpoint) {
    ss << m_gcs_endpoint->createInfo();
  }
  return ss.str();
}

void GroundTelemetry::add_settings_generic(
    const std::vector<openhd::Setting>& settings) {
  std::lock_guard<std::mutex> guard(m_components_lock);
  m_generic_mavlink_param_provider->add_params(settings);
  m_console->debug("Added parameter component");
}

void GroundTelemetry::settings_generic_ready() {
  m_generic_mavlink_param_provider->set_ready();
}

void GroundTelemetry::add_external_ground_station_ip(
    const openhd::ExternalDevice& ext_device) {
  m_console->debug("add_external_ground_station_ip {}", ext_device.to_string());
  if (m_gcs_endpoint) {
    m_gcs_endpoint->addAnotherDestIpAddress(ext_device.external_device_ip);
  }
}

void GroundTelemetry::remove_external_ground_station_ip(
    const openhd::ExternalDevice& ext_device) {
  m_console->debug("remove_external_ground_station_ip {}",
                   ext_device.to_string());
  if (m_gcs_endpoint) {
    m_gcs_endpoint->removeAnotherDestIpAddress(ext_device.external_device_ip);
  }
}

UartPriorityProfile GroundTelemetry::get_openhd_uart_priority_profile() const {
  const auto& settings = m_gnd_settings->get_settings();
  UartPriorityProfile profile{};
  profile.rc_priority = settings.openhd_uart_priority_rc;
  profile.openhd_priority = settings.openhd_uart_priority_openhd;
  profile.flight_controller_priority = settings.openhd_uart_priority_fc;
  profile.fc_sys_id = settings.fc_sys_id;
  return profile;
}

std::vector<openhd::Setting> GroundTelemetry::get_all_settings() {
  std::vector<openhd::Setting> ret{};
  openhd::battery::register_parameters(
      ret, *m_gnd_settings, [this](const openhd::battery::Inputs& inputs) {
        m_ohd_main_component->set_battery_inputs(inputs);
      });
  // and this allows an advanced user to change its air unit to a ground unit
  // only expose this setting if OpenHD uses the file workaround to figure out
  // air or ground.
  if (openhd::tmp::file_air_or_ground_exists()) {
    auto c_config_boot_as_air = [](std::string, int value) {
      return openhd::tmp::handle_telemetry_change(value);
    };
    ret.push_back(openhd::Setting{"CONFIG_BOOT_AIR",
                                  openhd::IntSetting{0, c_config_boot_as_air}});
  }
  auto c_fc_sys_id = [this](std::string, int value) {
    if (value < 0 || value > 254 || value == OHD_SYS_ID_GROUND ||
        value == OHD_SYS_ID_AIR || value == QOPENHD_SYS_ID) {
      return false;
    }
    m_gnd_settings->unsafe_get_settings().fc_sys_id = value;
    m_gnd_settings->persist(false);
    if (m_ohd_main_component) {
      m_ohd_main_component->set_fc_sys_id(static_cast<uint8_t>(value));
    }
    return true;
  };
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::FC_SYS_ID_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_gnd_settings->get_settings().fc_sys_id),
          c_fc_sys_id}});
#ifdef OPENHD_TELEMETRY_SDL_FOR_JOYSTICK_FOUND
  if (true) {
    auto c_config_enable_joystick = [this](std::string, int value) {
      if (!openhd::validate_yes_or_no(value)) return false;
      m_gnd_settings->unsafe_get_settings().enable_rc_over_joystick = value;
      m_gnd_settings->persist();
      if (m_gnd_settings->unsafe_get_settings().enable_rc_over_joystick) {
        enable_joystick();
      } else if (m_joystick_monitor && m_rc_joystick_sender) {
        m_rc_joystick_sender->set_transmit_enabled(false);
      } else {
        disable_joystick();
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        "ENABLE_JOY_RC",
        openhd::IntSetting{
            static_cast<int>(
                m_gnd_settings->get_settings().enable_rc_over_joystick),
            c_config_enable_joystick}});
    ret.push_back(openhd::Setting{"JOY_MAP_V2", openhd::IntSetting{1, nullptr}, nullptr, true});
    ret.push_back(openhd::Setting{"JOY_MONITOR", openhd::IntSetting{0,
        [this](std::string, int value) {
          if (!openhd::validate_yes_or_no(value)) return false;
          m_joystick_monitor = value != 0;
          if (m_joystick_monitor) enable_joystick();
          if (m_rc_joystick_sender) m_rc_joystick_sender->set_monitor_enabled(m_joystick_monitor);
          if (!m_joystick_monitor && !m_gnd_settings->get_settings().enable_rc_over_joystick)
            disable_joystick();
          return true;
        }}});
    // We always expose these params, regardless if joy is enabled or disabled
    auto c_rc_over_joystick_update_rate_hz = [this](std::string, int value) {
      if (!openhd::telemetry::ground::valid_joystick_update_rate(value))
        return false;
      m_gnd_settings->unsafe_get_settings().rc_over_joystick_update_rate_hz =
          value;
      m_gnd_settings->persist();
      if (m_rc_joystick_sender) {
        m_rc_joystick_sender->change_update_rate(value);
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        "RC_UPDATE_HZ",
        openhd::IntSetting{
            static_cast<int>(
                m_gnd_settings->get_settings().rc_over_joystick_update_rate_hz),
            c_rc_over_joystick_update_rate_hz}});
    auto c_rc_over_joystick_channel_mapping = [this](std::string,
                                                     std::string value) {
      m_console->debug("Change channel mapping {}", value);
      const auto parsed = openhd::convert_string_to_channel_mapping(value);
      if (parsed == std::nullopt) {
        m_console->warn("Not a valid channel mapping");
        return false;
      }
      m_gnd_settings->unsafe_get_settings().rc_channel_mapping = value;
      m_gnd_settings->persist();
      if (m_rc_joystick_sender) {
        m_rc_joystick_sender->update_channel_mapping(parsed.value());
      }
      return true;
    };
    ret.push_back(openhd::Setting{
        "RC_CHAN_MAP",
        openhd::StringSetting{m_gnd_settings->get_settings().rc_channel_mapping,
                              c_rc_over_joystick_channel_mapping}});
  }
#endif
  if (true) {
    auto c_gnd_uart_connection_type = [this](std::string, std::string value) {
      if (!value.empty() && value != "DEFAULT" && !OHDFilesystemUtil::exists(value)) {
        m_console->warn("{} is not a valid serial", value);
      }
      m_gnd_settings->unsafe_get_settings().gnd_uart_connection_type = value;
      m_gnd_settings->persist();
      setup_uart();
      return true;
    };
    auto c_gnd_uart_baudrate = [this](std::string, int value) {
      if (!SerialEndpoint::is_valid_linux_baudrate(value)) return false;
      m_gnd_settings->unsafe_get_settings().gnd_uart_baudrate = value;
      m_gnd_settings->persist();
      setup_uart();
      return true;
    };
    auto c_gnd_uart_flow = [this](std::string, int value) {
      if (!openhd::validate_yes_or_no(value)) return false;
      m_gnd_settings->unsafe_get_settings().gnd_uart_flow_control = value;
      m_gnd_settings->persist();
      setup_uart();
      return true;
    };
    ret.push_back(openhd::Setting{
        "TRACKER_UART_OUT",
        openhd::StringSetting{
            m_gnd_settings->get_settings().gnd_uart_connection_type,
            c_gnd_uart_connection_type},
        [this] {
            const auto& value =
                m_gnd_settings->get_settings().gnd_uart_connection_type;
            return openhd::telemetry::serial_port_metadata(
                value, serial_openhd_param_to_linux_fd(value, SerialPortRole::Tracker)
                           .value_or(""));
        }});
    ret.push_back(openhd::Setting{
        openhd::telemetry::ground::TRACKER_UART_BAUD_PARAM,
        openhd::IntSetting{
            static_cast<int>(m_gnd_settings->get_settings().gnd_uart_baudrate),
            c_gnd_uart_baudrate}});
    ret.push_back(openhd::Setting{
        openhd::telemetry::ground::TRACKER_UART_FLOW_PARAM,
        openhd::IntSetting{
            static_cast<int>(
                m_gnd_settings->get_settings().gnd_uart_flow_control),
            c_gnd_uart_flow}});
  }
  auto c_openhd_uart_conn = [this](std::string, std::string value) {
    m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_connection =
        value;
    m_gnd_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_enable = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_enabled = value;
    m_gnd_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_baud = [this](std::string, int value) {
    if (!SerialEndpoint::is_valid_linux_baudrate(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_baudrate =
        value;
    m_gnd_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_flow = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_flow_control =
        value;
    m_gnd_settings->persist();
    setup_openhd_uart_telemetry();
    return true;
  };
  auto c_openhd_uart_prio_rc = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_priority_rc = value;
    m_gnd_settings->persist(false);
    return true;
  };
  auto c_openhd_uart_prio_ohd = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_priority_openhd = value;
    m_gnd_settings->persist(false);
    return true;
  };
  auto c_openhd_uart_prio_fc = [this](std::string, int value) {
    if (!UartPrioritizer::valid_priority_value(value)) return false;
    m_gnd_settings->unsafe_get_settings().openhd_uart_priority_fc = value;
    m_gnd_settings->persist(false);
    return true;
  };
  auto c_telemetry_logging = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_gnd_settings->unsafe_get_settings().telemetry_logging_enabled = value;
    m_gnd_settings->persist(false);
    openhd::TelemetryRecorder::instance().set_enabled(value != 0);
    return true;
  };

  auto c_adsb_enable = [this](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    m_gnd_settings->unsafe_get_settings().adsb_enable = value == 1;
    m_gnd_settings->persist();
    m_adsb_enabled_requested.store(value == 1, std::memory_order_relaxed);
    return true;
  };
  auto c_openhd_logging = [](std::string, int value) {
    if (!openhd::validate_yes_or_no(value)) return false;
    return openhd::log::set_persistent_logging_enabled(value != 0, true);
  };
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_TELEMETRY_PARAM,
      openhd::StringSetting{
          m_gnd_settings->get_settings().openhd_uart_telemetry_connection,
          c_openhd_uart_conn},
      [this] {
          const auto& value =
              m_gnd_settings->get_settings().openhd_uart_telemetry_connection;
          return openhd::telemetry::serial_port_metadata(
              value, serial_openhd_param_to_linux_fd(value, SerialPortRole::OpenHD)
                         .value_or(""));
      }});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_TELEMETRY_ENABLE_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_telemetry_enabled),
          c_openhd_uart_enable}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_TELEMETRY_BAUD_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_telemetry_baudrate),
          c_openhd_uart_baud}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_TELEMETRY_FLOW_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_gnd_settings->get_settings()
                               .openhd_uart_telemetry_flow_control),
          c_openhd_uart_flow}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_PRIORITY_RC_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_priority_rc),
          c_openhd_uart_prio_rc}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_PRIORITY_OHD_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_priority_openhd),
          c_openhd_uart_prio_ohd}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_UART_PRIORITY_FC_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().openhd_uart_priority_fc),
          c_openhd_uart_prio_fc}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::TELEMETRY_LOGGING_PARAM,
      openhd::IntSetting{
          static_cast<int>(
              m_gnd_settings->get_settings().telemetry_logging_enabled),
          c_telemetry_logging}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::OPENHD_LOGGING_PARAM,
      openhd::IntSetting{
          static_cast<int>(openhd::log::persistent_logging_enabled()),
          c_openhd_logging,
          []() {
            return static_cast<int>(
                openhd::log::persistent_logging_enabled());
          }}});
  ret.push_back(openhd::Setting{
      openhd::telemetry::ground::ADSB_ENABLE_PARAM,
      openhd::IntSetting{
          static_cast<int>(m_gnd_settings->get_settings().adsb_enable),
          c_adsb_enable}});
  openhd::testing::append_dummy_if_empty(ret);
  return ret;
}

void GroundTelemetry::setup_uart() {
  if (m_ignoreSerial) {
    if (m_endpoint_tracker) m_endpoint_tracker->disable();
    return;
  }
  assert(m_gnd_settings);
  using namespace openhd::telemetry;
  const auto uart_linux_fd = serial_openhd_param_to_linux_fd(
      m_gnd_settings->get_settings().gnd_uart_connection_type,
      SerialPortRole::Tracker);
  if (uart_linux_fd.has_value()) {
    SerialEndpoint::HWOptions options{};
    options.linux_filename = uart_linux_fd.value();
    options.baud_rate = m_gnd_settings->get_settings().gnd_uart_baudrate;
    options.flow_control = m_gnd_settings->get_settings().gnd_uart_flow_control;
    options.enable_reading = false;
    m_endpoint_tracker->configure(options, "gnd_ser",
                                  [this](std::vector<MavlinkMessage> messages) {
                                    this->on_messages_tracker(messages);
                                  });
  } else {
    m_endpoint_tracker->disable();
  }
}

void GroundTelemetry::setup_openhd_uart_telemetry() {
  if (m_ignoreSerial) {
    openhd::SecondaryTelemetryStatus::instance().set_configured("UART", false);
    if (m_openhd_uart_serial) m_openhd_uart_serial->disable();
    return;
  }
  if (!m_openhd_uart_serial) return;
  const auto& settings = m_gnd_settings->get_settings();
  if (!settings.openhd_uart_telemetry_enabled) {
    openhd::SecondaryTelemetryStatus::instance().set_configured("UART", false);
    m_openhd_uart_serial->disable();
    return;
  }
  const auto uart_linux_fd = serial_openhd_param_to_linux_fd(
      settings.openhd_uart_telemetry_connection, SerialPortRole::OpenHD);
  if (!uart_linux_fd.has_value()) {
    openhd::SecondaryTelemetryStatus::instance().set_configured("UART", false);
    m_openhd_uart_serial->disable();
    return;
  }
  SerialEndpoint::HWOptions options{};
  options.linux_filename = uart_linux_fd.value();
  options.baud_rate = settings.openhd_uart_telemetry_baudrate;
  options.flow_control = settings.openhd_uart_telemetry_flow_control;
  options.enable_reading = true;
  openhd::SecondaryTelemetryStatus::instance().set_configured("UART", true);
  m_openhd_uart_serial->configure(
      options, "openhd_uart",
      [this](const std::vector<MavlinkMessage> messages) {
        if (!messages.empty()) {
          openhd::SecondaryTelemetryStatus::instance().note_received("UART");
        }
        auto filtered = m_uart_deduplicator.filter_and_mark(messages);
        if (filtered.empty()) return;
        on_messages_air_unit(filtered);
      });
}

void GroundTelemetry::configure_openhd_uart_telemetry(
    const std::optional<std::string>& device_path) {
  if (!device_path.has_value()) {
    return;
  }
  if (m_ignoreSerial) {
    m_console->info("Ignoring OpenHD UART telemetry CLI override because serial setup is disabled");
    return;
  }
  m_console->info("CLI override for OpenHD UART telemetry: {}",
                  device_path.value());
  m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_connection =
      device_path.value();
  m_gnd_settings->unsafe_get_settings().openhd_uart_telemetry_enabled = true;
  m_gnd_settings->persist();
  setup_openhd_uart_telemetry();
}

void GroundTelemetry::set_link_handle(std::shared_ptr<OHDLink> link) {
  // only call this once, we do not support changing the link handle at run time
  assert(m_link_endpoint == nullptr);
  m_link_endpoint = std::make_unique<LinkEndpoint>(link, "link_tx");
  m_link_endpoint->registerCallback([this](std::vector<MavlinkMessage> messages) {
    auto filtered = m_uart_deduplicator.filter_and_mark(messages);
    if (!filtered.empty()) {
      on_messages_air_unit(filtered);
    }
  });
}

#ifdef OPENHD_TELEMETRY_SDL_FOR_JOYSTICK_FOUND
void GroundTelemetry::enable_joystick() {
  if (m_rc_joystick_sender != nullptr) {
    m_rc_joystick_sender->set_transmit_enabled(m_gnd_settings->get_settings().enable_rc_over_joystick);
    return;
  }
  auto cb = [this](std::array<uint16_t, 18> channels) {
    // Dirty - we want the message both in the GCS station for debugging BUT
    // need to perform some annoying workaround for ARDUPILOT in regard to the
    // SYS id. Which is why we send the same data as 2 different messages to the
    // air unit(FC) and to the GCS stations, and the message for the air unit
    // has the "wrong" source sys id so to say See
    // https://github.com/ArduPilot/ardupilot/blob/master/libraries/GCS_MAVLink/GCS_Common.cpp#L3507
    // and https://github.com/ArduPilot/ardupilot/issues/1515
    auto msg_for_air =
        rc_channels_override_from_array(QOPENHD_SYS_ID, 1, channels, 0, 0);
    send_messages_air_unit({msg_for_air});
    // to the GCS stations
    auto msg_for_gcs =
        rc_channels_override_from_array(OHD_SYS_ID_GROUND, 0, channels, 0, 0);
    send_messages_ground_station_clients({msg_for_gcs});
  };
  auto mapping_parsed = openhd::convert_string_to_channel_mapping_or_default(
      m_gnd_settings->get_settings().rc_channel_mapping);
  m_rc_joystick_sender = std::make_unique<RcJoystickSender>(
      cb, m_gnd_settings->get_settings().rc_over_joystick_update_rate_hz,
      mapping_parsed, [this](std::array<uint16_t,18> values) {
        mavlink_rc_channels_t raw{};
        raw.chancount = 18;
        raw.rssi = UINT8_MAX;
        raw.chan1_raw = values[0];
        raw.chan2_raw = values[1];
        raw.chan3_raw = values[2];
        raw.chan4_raw = values[3];
        raw.chan5_raw = values[4];
        raw.chan6_raw = values[5];
        raw.chan7_raw = values[6];
        raw.chan8_raw = values[7];
        raw.chan9_raw = values[8];
        raw.chan10_raw = values[9];
        raw.chan11_raw = values[10];
        raw.chan12_raw = values[11];
        raw.chan13_raw = values[12];
        raw.chan14_raw = values[13];
        raw.chan15_raw = values[14];
        raw.chan16_raw = values[15];
        raw.chan17_raw = values[16];
        raw.chan18_raw = values[17];
        MavlinkMessage message{};
        mavlink_msg_rc_channels_encode(OHD_SYS_ID_GROUND, 0, &message.m, &raw);
        send_messages_ground_station_clients({message});
      }, m_gnd_settings->get_settings().enable_rc_over_joystick);
  m_rc_joystick_sender->set_monitor_enabled(m_joystick_monitor);
  m_console->info("Joystick reader started");
}
void GroundTelemetry::disable_joystick() {
  if (m_rc_joystick_sender == nullptr) {
    m_console->warn("Joy already disabled");
    return;
  }
  // Destruction might block, which is not ideal, but hey
  m_console->debug("Disable joy begin");
  m_rc_joystick_sender = nullptr;
  m_console->debug("Disable joy end");
}
#endif
