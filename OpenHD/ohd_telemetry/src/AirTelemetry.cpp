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

#include "AirTelemetry.h"
#include "video_feedback_uart.h"

#include "endpoints/SerialPortDiscovery.h"

#include "openhd_secondary_telemetry.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "openhd_detection_wire.hpp"
#include "openhd_platform.h"

#include "mav_helper.h"
#include "mavsdk_temporary/XMavlinkParamProvider.h"
#include "routing/Routes.h"
#include "routing/TrafficLog.h"
#include "openhd_spdlog.h"
#include "internal/AdsbComponent.h"
#include "internal/CameraControlComponent.h"
#include "openhd_util.h"
#include "openhd_util_time.h"

using openhd::telemetry::record_mavlink_messages;
namespace routes = openhd::telemetry::routes;

namespace {

// Receive at most one current result per telemetry tick, after normal traffic.
class DetectionReceiver {
 public:
  explicit DetectionReceiver(bool enabled) {
    if (!enabled) return;
    using namespace openhd::detection;
    fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ < 0) return;
    const auto addr = address(kResultSocket);
    unlink(kResultSocket);
    if (bind(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
        chmod(kResultSocket, 0600) == 0) {
      return;
    }
    close(fd_);
    fd_ = -1;
    openhd::log::get_default()->warn("Cannot open NPU detection result socket");
  }

  ~DetectionReceiver() {
    if (fd_ >= 0) {
      close(fd_);
      unlink(openhd::detection::kResultSocket);
    }
  }

  std::optional<MavlinkMessage> poll() const {
    using namespace openhd::detection;
    if (fd_ < 0) return {};
    std::array<uint8_t, kMaxResult> bytes{};
    Result latest;
    const auto now = monotonic_ms();
    for (int i = 0; i < 8; ++i) {
      const auto size = recv(fd_, bytes.data(), bytes.size(), MSG_TRUNC);
      if (size < 0) break;
      if (static_cast<size_t>(size) <= bytes.size()) {
        decode_local_result(bytes.data(), size, now, latest);
      }
    }
    if (!latest.size) return {};
    mavlink_data96_t payload{};
    payload.type = kMavlinkDataType;
    payload.len = latest.size;
    std::copy_n(latest.payload.data(), latest.size, payload.data);
    MavlinkMessage message{};
    mavlink_msg_data96_encode(OHD_SYS_ID_AIR, MAV_COMP_ID_ONBOARD_COMPUTER,
                              &message.m, &payload);
    return message;
  }

 private:
  int fd_ = -1;
};

}  // namespace

AirTelemetry::AirTelemetry(bool ignoreSerial)
    : MavlinkSystem(OHD_SYS_ID_AIR), m_ignoreSerial(ignoreSerial) {
  m_console = openhd::log::create_or_get("air_tele");
  assert(m_console);
  m_air_settings = std::make_unique<openhd::telemetry::air::SettingsHolder>();
  openhd::TelemetryRecorder::instance().set_enabled(
      m_air_settings->get_settings().telemetry_logging_enabled);
  m_fc_serial = std::make_unique<SerialEndpointManager>();
  m_openhd_uart_serial = std::make_unique<SerialEndpointManager>();
  m_sbus_output = std::make_unique<SbusOutput>();
  const auto& settings = m_air_settings->get_settings();
  openhd::telemetry::FcFirmwareDetector::Config detection;
  detection.version_timeout_ms = std::clamp(settings.fc_detection_version_timeout_ms, 250, 30000);
  detection.parameter_timeout_ms = std::clamp(settings.fc_detection_parameter_timeout_ms, 250, 30000);
  detection.disconnect_timeout_ms = std::clamp(settings.fc_detection_disconnect_timeout_ms, 4000, 60000);
  detection.retries = std::clamp(settings.fc_detection_retries, 0, 2);
  m_ohd_main_component = std::make_shared<OHDMainComponent>(_sys_id, true, detection);
  m_ohd_main_component->set_fc_sys_id(
      static_cast<uint8_t>(m_air_settings->get_settings().fc_sys_id));
  m_components.add(std::make_shared<CameraControlComponent>());
  m_components.add(m_ohd_main_component);
  //
  m_generic_mavlink_param_provider = std::make_shared<XMavlinkParamProvider>(
      _sys_id, MAV_COMP_ID_ONBOARD_COMPUTER);
  if (OHDPlatform::instance().is_rpi()) {
    m_opt_gpio_control =
        std::make_unique<openhd::telemetry::rpi::GPIOControl>();
  }
  // NOTE: We don't call set ready yet, since we have to wait until other
  // modules have provided all their paramters.
  m_generic_mavlink_param_provider->add_params(get_all_settings());
  m_components.add(m_generic_mavlink_param_provider);
  m_components.request_adsb(m_air_settings->get_settings().adsb_enable);
  m_tcp_server = std::make_unique<TCPEndpoint>(
      openhd::TCPServer::Config{TCPEndpoint::DEFAULT_PORT});  // 1445
  if (m_tcp_server) {
    m_tcp_server->registerCallback(
        [this](std::vector<MavlinkMessage> messages) {
          // Technically not correct, but works
          on_messages_ground_unit(messages);
        });
  }
  if (m_ignoreSerial) {
    m_console->info("Serial setup disabled by CLI");
  } else {
    setup_uart();
    setup_openhd_uart_telemetry();
    setup_sbus_output();
  }
  m_console->debug("Created AirTelemetry");
}

AirTelemetry::~AirTelemetry() {
  // Ground requests can still arrive while the tethered TCP server is being
  // shut down. Drain all senders while their destinations are still alive.
  if (m_link_endpoint) m_link_endpoint->registerCallback(nullptr);
  if (m_tcp_server) m_tcp_server->registerCallback(nullptr);
  if (m_openhd_uart_serial) m_openhd_uart_serial->disable();
  if (m_fc_serial) m_fc_serial->disable();
  m_link_endpoint.reset();
  m_tcp_server.reset();
  openhd::SecondaryTelemetryStatus::instance().set_configured("UART", false);
}

void AirTelemetry::send_messages_fc(const routes::Batch& messages) {
  if (!m_fc_serial) return;
  routes::flight_controller(messages, [this](const auto& outgoing) {
    record_mavlink_messages(outgoing, "sent", "openhd_air", "flight_controller");
    m_fc_serial->send_messages_if_enabled(outgoing);
  });
}

void AirTelemetry::send_messages_ground_unit(
    std::vector<MavlinkMessage>& messages) {
  record_mavlink_messages(messages, "sent", "openhd_air", "ground_unit");
  if (m_link_endpoint) {
    routes::prepare_downlink(messages);
    m_link_endpoint->sendMessages(messages);
  }
  // Not technically correct, but works
  if (m_tcp_server) {
    m_tcp_server->sendMessages(messages);
  }
  if (m_openhd_uart_serial) {
    const auto prioritized_messages = m_uart_prioritizer.sort_by_priority(
        messages, get_openhd_uart_priority_profile());
    m_openhd_uart_serial->send_messages_if_enabled(prioritized_messages);
  }
}

void AirTelemetry::on_messages_fc(std::vector<MavlinkMessage>& messages) {
  // openhd::log::get_default()->debug("on_messages_fc {}",messages.size());
  // debugMavlinkMessage(message.m,"AirTelemetry::onMessageFC");
  // FC traffic is forwarded unchanged; detection only observes these messages.
  // debugMavlinkMessages(messages,"FC");
  MavlinkHelpers::maybe_sync_system_time_from_gps(messages);
  record_mavlink_messages(messages, "received", "flight_controller",
                          "openhd_air");
  send_messages_ground_unit(messages);
  m_ohd_main_component->check_fc_messages_for_actions(messages);
}

void AirTelemetry::on_messages_ground_unit(
    std::vector<MavlinkMessage>& messages) {
  // m_console->debug("on_messages_ground_unit {}", messages.size());
  record_mavlink_messages(messages, "received", "ground_unit", "openhd_air");
  for (const auto& message : messages) {
    if (message.m.sysid != OHD_SYS_ID_GROUND || message.m.compid != MAV_COMP_ID_ONBOARD_COMPUTER || message.m.msgid != MAVLINK_MSG_ID_DATA96) continue;
    mavlink_data96_t payload{};
    mavlink_msg_data96_decode(&message.m, &payload);
    if (payload.type != 0x52 || payload.len != 12 || std::memcmp(payload.data, "OHBR", 4) != 0 || payload.data[4] != 1) continue;
    uint32_t kbits = 0;
    for (unsigned i=0;i<4;++i) kbits |= uint32_t(payload.data[8+i]) << (8*i);
    if (kbits >= 64 && kbits <= openhd::bandwidth::kMaximumEncoderPoolKbits) openhd::LinkActionHandler::instance().receive_relay_bitrate_budget(kbits);
  }
  if (m_sbus_output) {
    for (const auto& msg : messages) {
      if (msg.m.msgid == MAVLINK_MSG_ID_RC_CHANNELS_OVERRIDE) {
        mavlink_rc_channels_override_t rc_override;
        mavlink_msg_rc_channels_override_decode(&msg.m, &rc_override);
        std::array<uint16_t, 18> channels{};
        channels[0] = rc_override.chan1_raw;
        channels[1] = rc_override.chan2_raw;
        channels[2] = rc_override.chan3_raw;
        channels[3] = rc_override.chan4_raw;
        channels[4] = rc_override.chan5_raw;
        channels[5] = rc_override.chan6_raw;
        channels[6] = rc_override.chan7_raw;
        channels[7] = rc_override.chan8_raw;
        channels[8] = rc_override.chan9_raw;
        channels[9] = rc_override.chan10_raw;
        channels[10] = rc_override.chan11_raw;
        channels[11] = rc_override.chan12_raw;
        channels[12] = rc_override.chan13_raw;
        channels[13] = rc_override.chan14_raw;
        channels[14] = rc_override.chan15_raw;
        channels[15] = rc_override.chan16_raw;
        channels[16] = rc_override.chan17_raw;
        channels[17] = rc_override.chan18_raw;
        m_sbus_output->update_channels(channels);
      }
    }
  }
  send_messages_fc(messages);
  m_components.receive(messages, [this](auto& reply) {
    send_messages_ground_unit(reply);
  });
}

void AirTelemetry::loop_infinite(openhd::telemetry::PeriodicLoop& loop,
                                 bool enableExtendedLogging) {
  const DetectionReceiver detection(OHDPlatform::instance().is_zero3w() &&
                                    openhd::detection::available());
  loop.run([&](auto loopBegin, bool report) {
    if (report && enableExtendedLogging && m_link_endpoint)
      m_console->debug(m_link_endpoint->createInfo());
    auto fc_requests = m_ohd_main_component->poll_fc_firmware();
    if (!fc_requests.empty()) send_messages_fc(fc_requests);
    if (loopBegin - m_last_fc_identity >= std::chrono::seconds(2)) {
      m_last_fc_identity = loopBegin;
      std::vector<MavlinkMessage> identity;
      for (const auto& id : {"FC_FW_INFO", "FC_FW_EVID"}) {
        auto message = m_generic_mavlink_param_provider->broadcast_read_only_string(id);
        if (message) identity.push_back(*message);
      }
      if (auto message = m_generic_mavlink_param_provider->broadcast_read_only_int("CAM_AF_MASK"))
        identity.push_back(*message);
      send_messages_ground_unit(identity);
    }
    m_components.tick(
        [this] { return std::make_shared<AdsbComponent>(_sys_id); },
        [this](auto& messages) { send_messages_ground_unit(messages); });
    if (auto result = detection.poll()) {
      std::vector<MavlinkMessage> messages{*result};
      send_messages_ground_unit(messages);
    }
  });
}

std::string AirTelemetry::create_debug() {
  std::stringstream ss;
  // ss<<"AT:\n";
  if (m_link_endpoint) {
    ss << m_link_endpoint->createInfo();
  }
  return ss.str();
}

void AirTelemetry::add_settings_generic(
    const std::vector<openhd::Setting>& settings) {
  m_components.configure([&] { m_generic_mavlink_param_provider->add_params(settings); });
  m_console->debug("Added parameter component");
}

void AirTelemetry::settings_generic_ready() {
  m_generic_mavlink_param_provider->set_ready();
}

void AirTelemetry::add_settings_camera_component(
    int camera_index, const std::vector<openhd::Setting>& settings) {
  assert(camera_index >= 0 && camera_index < 2);
  const auto cam_comp_id = MAV_COMP_ID_CAMERA + camera_index;
  auto param_server = std::make_shared<XMavlinkParamProvider>(
      _sys_id, cam_comp_id, std::chrono::seconds(1));
  param_server->add_params(settings);
  param_server->set_ready();
  m_components.add(param_server);
  m_console->debug("Added camera component");
}

UartPriorityProfile AirTelemetry::get_openhd_uart_priority_profile() const {
  const auto& settings = m_air_settings->get_settings();
  UartPriorityProfile profile{};
  profile.rc_priority = settings.openhd_uart_priority_rc;
  profile.openhd_priority = settings.openhd_uart_priority_openhd;
  profile.flight_controller_priority = settings.openhd_uart_priority_fc;
  profile.fc_sys_id = settings.fc_sys_id;
  return profile;
}

// Every time the UART configuration changes, we just re-start the UART (if it
// was already started) This properly handles all the cases, e.g cleaning up an
// existing uart connection if set.
void AirTelemetry::setup_uart() {
  if (m_ignoreSerial) {
    if (m_fc_serial) m_fc_serial->disable();
    return;
  }
  assert(m_air_settings);
  using namespace openhd::telemetry;
  const auto uart_linux_fd = serial_openhd_param_to_linux_fd(
      m_air_settings->get_settings().fc_uart_connection_type,
      SerialPortRole::Flight);
  if (uart_linux_fd.has_value()) {
    SerialEndpoint::HWOptions options{};
    options.linux_filename = uart_linux_fd.value();
    options.baud_rate = m_air_settings->get_settings().fc_uart_baudrate;
    options.flow_control = m_air_settings->get_settings().fc_uart_flow_control;
    options.enable_reading = true;
    m_fc_serial->configure(options, "fc_ser",
                           [this](std::vector<MavlinkMessage> messages) {
                             this->on_messages_fc(messages);
                           });
  } else {
    m_fc_serial->disable();
  }
}

void AirTelemetry::setup_openhd_uart_telemetry() {
  if (m_ignoreSerial) {
    openhd::SecondaryTelemetryStatus::instance().set_configured("UART", false);
    if (m_openhd_uart_serial) m_openhd_uart_serial->disable();
    return;
  }
  if (!m_openhd_uart_serial) return;
  const auto& settings = m_air_settings->get_settings();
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
        std::vector<MavlinkMessage> ordinary;
        for (const auto& msg : messages) {
          openhd::VideoFeedback v;
          if (openhd::unpack_video_feedback(msg, v))
            openhd::VideoFeedbackPort::air().deliver(v);
          else
            ordinary.push_back(msg);
        }
        if (ordinary.empty()) return;
        auto filtered = m_uart_deduplicator.filter_and_mark(ordinary);
        if (!filtered.empty()) {
          this->on_messages_ground_unit(filtered);
        }
      });
}

void AirTelemetry::setup_sbus_output() {
  if (m_ignoreSerial) {
    if (m_sbus_output) m_sbus_output->configure(SbusOutput::Options{});
    return;
  }
  if (!m_sbus_output) return;
  const auto& settings = m_air_settings->get_settings();
  SbusOutput::Options options{};
  options.enabled = settings.sbus_out_enabled;
  options.device = OHDUtil::str_equal(settings.sbus_uart_device, "DEFAULT")
                       ? "/dev/Sbus"
                       : settings.sbus_uart_device;
  options.update_rate_hz = settings.sbus_update_rate_hz;
  m_sbus_output->configure(options);
}

void AirTelemetry::configure_openhd_uart_telemetry(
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
  m_air_settings->unsafe_get_settings().openhd_uart_telemetry_connection =
      device_path.value();
  m_air_settings->unsafe_get_settings().openhd_uart_telemetry_enabled = true;
  m_air_settings->persist();
  setup_openhd_uart_telemetry();
}

void AirTelemetry::set_link_handle(std::shared_ptr<OHDLink> link) {
  m_link_endpoint = std::make_unique<LinkEndpoint>(link, "link_tx");
  m_link_endpoint->registerCallback([this](std::vector<MavlinkMessage> messages) {
    auto filtered = m_uart_deduplicator.filter_and_mark(messages);
    if (!filtered.empty()) {
      on_messages_ground_unit(filtered);
    }
  });
}
