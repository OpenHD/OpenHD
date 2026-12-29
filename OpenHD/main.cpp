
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

#include "openhd_ncurses_ui.h"
#ifdef OPENHD_ENABLE_GUI
#include "openhd_gui.h"
#endif
#include "openhd_reboot_util.h"

#include <OHDTelemetry.h>
#include "mavsdk_temporary/SettingsMavlinkServer.h"
#include <getopt.h>
#include <ohd_interface.h>
#ifdef ENABLE_AIR
#include <camera.hpp>
#include <ohd_video_air.h>
#include <ohd_video_air_generic_settings.h>
#include "gst_camera_process.h"
#endif  // ENABLE_AIR
#include <ohd_video_ground.h>

#include <csignal>
#include <exception>
#include <iostream>
#include <algorithm>
#include <cctype>
#include <memory>
#include <cstdlib>
#include <optional>
#include <system_error>
#include <vector>
#include <atomic>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstring>

#include "openhd_buttons.h"
#include "openhd_global_constants.hpp"
#include "openhd_platform.h"
#include "openhd_plugin_manager.h"
#include "openhd_profile.h"
#include "openhd_sock.h"
#include "openhd_action_handler.h"
#include "openhd_spdlog.h"
#include "openhd_temporary_air_or_ground.h"
#include "openhd_telemetry_recorder.h"
#include "openhd_config.h"
#include "openhd_util.h"
#include "openhd_settings_directories.h"
#include "openhd_util_filesystem.h"
#include "openhd_image_release.h"
#include "config_paths.h"
#include "include_json.hpp"
#include "wb_link_settings.h"

// |-------------------------------------------------------------------------------|
// |                         OpenHD core executable | | Weather you run as air
// (creates openhd air unit) or run as ground             | | (creates openhd
// ground unit) needs to be specified by either using the command| | line param
// (development) or using a text file (openhd images)                 | | Read
// the code documentation in this project for more info.                    |
// |-------------------------------------------------------------------------------|

// A few run time options, only for development. Most configuration is provided
// via sysutils (and exposed in the WebUI).
static const char optstr[] = "?:agcoret:";
static constexpr bool kRecordModeEnabled = false;
static const struct option long_options[] = {
    {"air", no_argument, nullptr, 'a'},
    {"ground", no_argument, nullptr, 'g'},
    {"clean-start", no_argument, nullptr, 'c'},
    {"no-hotspot", no_argument, nullptr, 'o'},
    {"emulate-monitor-card", no_argument, nullptr, 'e'},
    {"record-only", no_argument, nullptr, 'r'},
    {"run-time-seconds", required_argument, nullptr, 't'},
    {"openhd_uart_telemetry", optional_argument, nullptr, 0},
    {"ignore-serial", no_argument, nullptr, 0},
    {nullptr, 0, nullptr, 0},
};
    const std::string red = "\033[31m";
    const std::string green = "\033[32m";
    const std::string blue = "\033[94m";
    const std::string reset = "\033[0m";

namespace {
constexpr std::string_view kControlSocketDir = "/run/openhd";
constexpr std::string_view kControlSocketPath = "/run/openhd/openhd_ctrl.sock";
constexpr std::size_t kControlMaxLineLength = 4096;
constexpr const char* kEmulateMonitorLong = "--emulate-monitor-card";
constexpr const char* kEmulateMonitorShort = "-e";

bool argv_has_emulate_monitor_card(int argc, char* argv[]) {
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], kEmulateMonitorLong) == 0 ||
        std::strcmp(argv[i], kEmulateMonitorShort) == 0) {
      return true;
    }
  }
  return false;
}

std::string default_openhd_uart_telemetry_device_for_platform() {
  std::error_code ec;
  if (std::filesystem::exists("/dev/OpenHD", ec)) {
    return "/dev/OpenHD";
  }
  if (OHDPlatform::instance().is_orqa()) {
    return "/dev/ttymxc1";
  }
  return "/dev/serial1";
}

std::string trim_copy(std::string value) {
  auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
  value.erase(value.begin(),
              std::find_if(value.begin(), value.end(), not_space));
  value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(),
              value.end());
  return value;
}

std::string to_upper(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return std::toupper(c); });
  return value;
}

class OpenhdControlServer {
 public:
  explicit OpenhdControlServer(std::shared_ptr<OHDInterface> iface)
      : m_iface(std::move(iface)) {
    m_thread = std::thread([this]() { run(); });
  }

  ~OpenhdControlServer() {
    m_stop = true;
    if (m_server_fd >= 0) {
      ::close(m_server_fd);
      m_server_fd = -1;
    }
    if (m_thread.joinable()) {
      m_thread.join();
    }
    ::unlink(std::string(kControlSocketPath).c_str());
  }

 private:
  void run() {
    std::error_code ec;
    std::filesystem::create_directories(kControlSocketDir, ec);
    if (ec) {
      return;
    }

    ::unlink(std::string(kControlSocketPath).c_str());

    const int server_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd < 0) {
      return;
    }
    m_server_fd = server_fd;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, std::string(kControlSocketPath).c_str(),
                 sizeof(addr.sun_path) - 1);

    if (::bind(server_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
      ::close(server_fd);
      m_server_fd = -1;
      return;
    }

    if (::listen(server_fd, 4) < 0) {
      ::close(server_fd);
      m_server_fd = -1;
      return;
    }

    while (!m_stop) {
      pollfd pfd{};
      pfd.fd = server_fd;
      pfd.events = POLLIN;
      const int ready = ::poll(&pfd, 1, 500);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (ready == 0) {
        continue;
      }
      if (pfd.revents & POLLIN) {
        int client_fd = ::accept(server_fd, nullptr, nullptr);
        if (client_fd < 0) {
          continue;
        }
        handle_client(client_fd);
        ::close(client_fd);
      }
    }
  }

  void handle_client(int fd) {
    std::string buffer;
    buffer.reserve(256);
    char tmp[256];
    while (buffer.size() < kControlMaxLineLength) {
      const ssize_t count = ::recv(fd, tmp, sizeof(tmp), 0);
      if (count > 0) {
        buffer.append(tmp, static_cast<std::size_t>(count));
        const auto pos = buffer.find('\n');
        if (pos != std::string::npos) {
          buffer = buffer.substr(0, pos);
          break;
        }
        continue;
      }
      return;
    }

    if (buffer.empty()) {
      return;
    }

    auto parsed = nlohmann::json::parse(buffer, nullptr, false);
    if (parsed.is_discarded()) {
      send_response(fd, false, "Invalid JSON payload.");
      return;
    }
    if (!parsed.contains("type") ||
        parsed.value("type", "") != "openhd.link.control") {
      send_response(fd, false, "Unsupported control request.");
      return;
    }

    LinkControlRequest request{};
    if (parsed.contains("interface") && parsed["interface"].is_string()) {
      request.interface_name = parsed["interface"].get<std::string>();
    }
    if (parsed.contains("frequency_mhz") && parsed["frequency_mhz"].is_number_integer()) {
      request.frequency_mhz = parsed["frequency_mhz"].get<int>();
    }
    if (parsed.contains("channel_width_mhz") && parsed["channel_width_mhz"].is_number_integer()) {
      request.channel_width_mhz = parsed["channel_width_mhz"].get<int>();
    }
    if (parsed.contains("mcs_index") && parsed["mcs_index"].is_number_integer()) {
      request.mcs_index = parsed["mcs_index"].get<int>();
    }
    if (parsed.contains("tx_power_mw") && parsed["tx_power_mw"].is_number_integer()) {
      request.tx_power_mw = parsed["tx_power_mw"].get<int>();
    }
    if (parsed.contains("tx_power_index") && parsed["tx_power_index"].is_number_integer()) {
      request.tx_power_index = parsed["tx_power_index"].get<int>();
    }
    if (parsed.contains("power_level") && parsed["power_level"].is_string()) {
      const auto raw_level = trim_copy(parsed["power_level"].get<std::string>());
      if (!raw_level.empty()) {
        auto numeric = raw_level;
        if (!numeric.empty() && numeric.back() == '%') numeric.pop_back();
        char* end = nullptr;
        const long level = std::strtol(numeric.c_str(), &end, 10);
        if (!end || *end != '\0' ||
            level < openhd::WB_TX_POWER_LEVEL_MIN ||
            level > openhd::WB_TX_POWER_LEVEL_MAX_OVERDRIVE ||
            level % openhd::WB_TX_POWER_LEVEL_STEP != 0) {
          send_response(fd, false, "Invalid power level value.");
          return;
        }
        request.tx_power_level = static_cast<int>(level);
      }
    }

    const bool has_values = request.frequency_mhz.has_value() ||
                            request.channel_width_mhz.has_value() ||
                            request.mcs_index.has_value() ||
                            request.tx_power_mw.has_value() ||
                            request.tx_power_index.has_value() ||
                            request.tx_power_level.has_value();
    if (!has_values) {
      send_response(fd, false, "No RF values provided.");
      return;
    }

    std::string error;
    bool ok = false;
    if (!m_iface) {
      error = "OpenHD interface not ready.";
    } else {
      ok = m_iface->apply_link_control(request, &error);
    }
    send_response(fd, ok, error);
  }

  void send_response(int fd, bool ok, const std::string& message) {
    nlohmann::json payload;
    payload["type"] = "openhd.link.control.response";
    payload["ok"] = ok;
    if (!message.empty()) {
      payload["message"] = message;
    }
    auto serialized = payload.dump();
    serialized.push_back('\n');
    (void)::send(fd, serialized.data(), serialized.size(), MSG_NOSIGNAL);
  }

  std::shared_ptr<OHDInterface> m_iface;
  std::thread m_thread;
  std::atomic<bool> m_stop{false};
  int m_server_fd = -1;
};
}  // namespace

struct OHDRunOptions {
  bool run_as_air = false;
  bool reset_all_settings = false;
  bool reset_from_sysutil = false;
  bool record_only = false;
  bool no_hotspot=false;
  bool emulate_monitor_card = false;
  bool ignore_serial = false;
  int run_time_seconds = -1;  //-1= infinite, only usefully for debugging
  std::optional<std::string> openhd_uart_telemetry_device;
};

static void print_usage() {
  std::stringstream ss;
  ss << "Usage: \n";
  ss << "--help -h         [Print this help message] \n";
  ss << "--air -a          [Run as air, creates dummy camera if no "
        "camera is found] \n";
  ss << "--ground -g       [Run as ground, no camera detection] \n";
  ss << "--clean-start -c  [Wipe all persistent settings OpenHD has "
        "written, can fix any boot issues when switching hw around] \n";
  ss << "--no-hotspot      [disable WiFi hotspot on ground] \n";
  ss << "--record-only -r  [Record video without streaming it";
  if (!kRecordModeEnabled) {
    ss << " (disabled)";
  }
  ss << "] \n";
  ss << "--emulate-monitor-card -e [Use a simulated monitor-mode WiFi card] \n";
  ss << "--run-time-seconds -t [Manually specify run time (default "
        "infinite),for debugging] \n";
  // Static text: resolving the platform default here would run platform
  // discovery, which needs root and sysutils.
  ss << "--openhd_uart_telemetry [optional serial device, default "
        "/dev/OpenHD if present, /dev/ttymxc1 on ORQA, else /dev/serial1] \n";
  ss << "--ignore-serial [Do not set up any serial telemetry endpoints] \n";
  std::cout << ss.str() << std::flush;
}

static OHDRunOptions parse_run_parameters(int argc, char *argv[]) {
  OHDRunOptions ret{};
  int c;
  // If this value gets set, we assume a developer is working on OpenHD and skip
  // the discovery via file(s).
  std::optional<bool> commandline_air = std::nullopt;
  int option_index = 0;
  while ((c = getopt_long(argc, argv, optstr, long_options, &option_index)) !=
         -1) {
    const char *tmp_optarg = optarg;
    switch (c) {
      case 0: {
        const std::string option_name = long_options[option_index].name;
        if (option_name == "openhd_uart_telemetry") {
          if (optarg != nullptr) {
            ret.openhd_uart_telemetry_device = optarg;
          } else {
            ret.openhd_uart_telemetry_device =
                default_openhd_uart_telemetry_device_for_platform();
          }
        } else if (option_name == "ignore-serial") {
          ret.ignore_serial = true;
        }
        break;
      }
      case 'a':
        if (commandline_air != std::nullopt) {
          // Already set, e.g. --ground is already used
          std::cerr << "Please use either air or ground as param\n";
          exit(1);
        }
        commandline_air = true;
        break;
      case 'g':
        // Already set, e.g. --air is already used
        if (commandline_air != std::nullopt) {
          std::cerr << "Please use either air or ground as param\n";
          exit(1);
        }
        commandline_air = false;
        break;
      case 'c':
        ret.reset_all_settings = true;
        break;
      case 'o':
        ret.no_hotspot = true;
        break;
      case 'e':
        ret.emulate_monitor_card = true;
        openhd::set_wifi_monitor_card_emulate_override(true);
        break;
      case 'r':
        if (commandline_air != std::nullopt && commandline_air.value() == false) {
          std::cerr << "Record-only requires air mode\n";
          exit(1);
        }
        commandline_air = true;
        if (!kRecordModeEnabled) {
          std::cerr << "Record-only mode is temporarily disabled; running as air.\n";
          break;
        }
        ret.record_only = true;
        break;
      case 't':
        ret.run_time_seconds = atoi(tmp_optarg);
        break;
      case '?':
      default:
        print_usage();
        exit(1);
    }
  }
  const auto sysutil_settings = openhd::request_sysutil_settings();
  if (sysutil_settings.has_value() && sysutil_settings->has_reset &&
      sysutil_settings->reset_requested) {
    ret.reset_all_settings = true;
    ret.reset_from_sysutil = true;
  }
  if (commandline_air == std::nullopt) {
    // command line parameters not used, use the file(s) for detection (default
    // for normal OpenHD images) The logs/checks here are just to help
    // developer(s) avoid common misconfigurations
    const bool has_run_mode =
        sysutil_settings.has_value() && sysutil_settings->has_run_mode;
    const bool run_as_air =
        has_run_mode && sysutil_settings->run_as_air;
    const bool run_record_only =
        has_run_mode && sysutil_settings->run_record_only;
    bool error = false;
    if (!has_run_mode) {  // no sysutils setting exists
      // Just run as ground
      ret.run_as_air = false;
      error = true;
    } else {
      ret.run_as_air = run_as_air;
      ret.record_only = run_record_only;
    }
  } else {
    // command line parameters used, just validate they are not mis-configured
    assert(commandline_air.has_value());
    ret.run_as_air = commandline_air.value();
    openhd::SysutilSettingsUpdate update{};
    if (ret.record_only) {
      update.run_mode = "record";
    } else {
      update.run_as_air = ret.run_as_air;
    }
    (void)openhd::update_sysutil_settings(update);
  }
  if (!kRecordModeEnabled && ret.record_only) {
    std::cerr << "Record-only mode is temporarily disabled; running as air.\n";
    ret.record_only = false;
  }
  if (ret.record_only) {
    ret.no_hotspot = true;
  }
#ifndef ENABLE_AIR
  if (ret.run_as_air) {
    std::cerr << "NOTE: COMPILED WITH GROUND ONLY SUPPORT,RUNNING AS GND"
              << std::endl;
    ret.run_as_air = false;
  }
#endif
  return ret;
}

int main(int argc, char *argv[]) {
  // Answer --help before the root check, the dashboard and the sysutils wait.
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
      print_usage();
      return 0;
    }
  }
#ifdef ENABLE_AIR
  // Workers must bypass the singleton guard, dashboard, telemetry and radio.
  const int worker_result = run_camera_worker_if_requested(argc, argv);
  if (worker_result >= 0) return worker_result;
#endif
#ifdef OPENHD_ENABLE_GUI
  // The lab controller exclusively owns the selected radio. Do not start the
  // normal interface/video workers against the same USB device.
  return openhd::ui::run_wifi_test_gui();
#endif
  openhd::ui::DashboardAction dashboard_action = openhd::ui::DashboardAction::None;
  // Curses changes the terminal's stdio state. Initialize it before OpenHD
  // starts any worker threads that can concurrently log to stdout.
#ifndef OPENHD_ENABLE_GUI
  openhd::ui::init_ncurses();
#endif
  if (openhd::ui::ncurses_active()) {
    openhd::log::enable_debug_logging_for_dashboard();
  }
  // OpenHD needs to be run as root!
  OHDUtil::terminate_if_not_root();
  if (OHDFilesystemUtil::exists("/run/openhd/hold.pid")) {
      std::exit(0);
  }
  auto& reporter = openhd::Reporter::instance();
  reporter.report(openhd::State::Booting);
  const bool emulate_monitor_card = argv_has_emulate_monitor_card(argc, argv);
  if (emulate_monitor_card) {
    openhd::set_wifi_monitor_card_emulate_override(true);
  } else {
    if (!openhd::wait_for_sysutils()) {
      const auto compatible =
          OHDFilesystemUtil::opt_read_file("/proc/device-tree/compatible", false);
      if (std::getenv("OPENHD_REQUIRE_SYSUTILS") ||
          (compatible && compatible->find("radxa,zero3w") != std::string::npos)) {
        std::cerr << "SysUtils has not loaded the Zero 3W boot settings; retrying startup.\n";
        return 1;
      }
      std::cerr << "WARN: sysutils socket not ready after 30s, continuing.\n";
    }
  }
  openhd::log::initialize_persistent_logging();
  const OHDRunOptions options = parse_run_parameters(argc, argv);
  // Create the folder structure
  openhd::generateSettingsDirectoryIfNonExists();
  const auto platform = OHDPlatform::instance();
  reporter.report(openhd::State::Starting);
  // Generate the keys and delete pw if needed
  OHDInterface::generate_keys_from_pw_if_exists_and_delete();
  // Parse the program arguments
  // This is the console we use inside main, in general different openhd
  // modules/classes have their own loggers with different tags
  std::shared_ptr<spdlog::logger> m_console =
      openhd::log::create_or_get("main");
  assert(m_console);

  // Create the run telemetry log immediately so every OpenHD run leaves a log
  // file, even if link stats or FC telemetry arrive later.
  openhd::TelemetryRecorder::instance();

  // not guaranteed, but better than nothing, check if openhd is already running
  // (kinda) and print warning if yes.
  openhd::check_currently_running_file_and_write();

  // Create and link all the OpenHD modules.
  try {
    std::vector<std::string> startup_errors;
    // This results in fresh default values for all modules (e.g. interface,
    // telemetry, video)
    bool reset_performed = false;
    if (options.reset_all_settings) {
      openhd::clean_all_settings();
      reset_performed = true;
    }
    if (openhd::ButtonManager::instance().user_wants_reset_openhd_core()) {
      openhd::clean_all_settings();
      reset_performed = true;
    }
    if (options.reset_from_sysutil && reset_performed) {
      openhd::SysutilSettingsUpdate update{};
      update.reset_requested = false;
      (void)openhd::update_sysutil_settings(update);
    }
    // Profile no longer depends on n discovered cameras,
    // But if we are air, we have at least one camera, sw if no camera was found
    const auto profile = DProfile::discover(options.run_as_air);
    write_profile_manifest(profile);
    openhd::PluginManager::instance().load_plugins(profile.is_air);

    {  // Print all the arguments the OHD main executable is started with
      bool validLicense = false;
      if (OHDFilesystemUtil::exists("/usr/local/share/openhd/license")) {
        validLicense = true;
      }
      std::cout << "\033[2J\033[1;1H";  // clear terminal
      std::stringstream ss;
      ss << openhd::get_ohd_version_as_string() << "\n";
      ss << "Built: " << __DATE__ << " " << __TIME__ << "\n";
      ss << "Platform: "
         << x_platform_type_to_string(platform.platform_type) << "\n";
#ifdef ENABLE_AIR
      std::string camera_info = "N/A";
      if (profile.is_air) {
        AirCameraGenericSettingsHolder camera_settings;
        camera_info =
            x_cam_type_to_string(
                camera_settings.get_settings().primary_camera_type);
      }
      ss << "Camera: " << camera_info << "\n";
#endif
      ss << "\n";
      ss << blue;
      ss << "  #######  ########  ######## ##    ## ##     ## ######## \n";
      ss << " ##     ## ##     ## ##       ###   ## ##     ## ##     ##\n";
      ss << " ##     ## ##     ## ##       ####  ## ##     ## ##     ##\n";
      ss << " ##     ## ########  ######   ## ## ## ######### ##     ##\n";
      ss << " ##     ## ##        ##       ##  #### ##     ## ##     ##\n";
      ss << " ##     ## ##        ##       ##   ### ##     ## ##     ##\n";
      ss << "  #######  ##        ######## ##    ## ##     ## ######## \n";
      ss << reset;
      if (!validLicense) {
        ss << "----------------------- " << blue << "OpenSource" << reset
           << " -----------------------\n";
      } else {
        ss << "----------------------- " << green << "Enterprise" << reset
           << " -----------------------\n";
      }
      ss << "\n";

      if (options.record_only) {
        ss << "--------------------- " << green << "Record Mode" << reset
           << " ---------------------\n";
      } else if (options.run_as_air) {
        ss << "----------------------- " << green << "Air Unit" << reset
           << " -----------------------\n";
      } else {
        ss << "----------------------- " << red << "Ground Unit" << reset
           << " ----------------------\n";
      }

      if (options.reset_all_settings) {
        ss << red << "Reset Settings" << reset << "\n";
      }
      ss << "\n";

      // ss << "Git info:Branch:" << git_Branch() << " SHA:" << git_CommitSHA1()
      // << " Dirty:" << OHDUtil::yes_or_no(git_AnyUncommittedChanges()) << "\n";
      std::cout << ss.str() << std::flush;
      // openhd::debug_config();
      // OHDInterface::print_internal_fec_optimization_method();
    }

    // Intentionally do not manage qopenhd via systemctl from OpenHD.

    // create the global action handler that allows openhd modules to
    // communicate with each other e.g. when the rf link in ohd_interface needs
    // to talk to the camera streams to reduce the bitrate
    openhd::LinkActionHandler::instance();

    // We start ohd_telemetry as early as possible, since even without a link
    // (transmission) it still picks up local log message(s) and forwards them
    // to any ground station clients (e.g. QOpenHD)
    std::shared_ptr<OHDTelemetry> ohdTelemetry = nullptr;
    if (!options.record_only) {
      ohdTelemetry = std::make_shared<OHDTelemetry>(
          profile, false, options.ignore_serial);
      if (!options.ignore_serial &&
          options.openhd_uart_telemetry_device.has_value()) {
        ohdTelemetry->configure_openhd_uart_telemetry(
            options.openhd_uart_telemetry_device);
      }
    }

    // Then start ohdInterface, which discovers detected wifi cards and more.
    std::shared_ptr<OHDInterface> ohdInterface = nullptr;
    std::unique_ptr<OpenhdControlServer> controlServer = nullptr;
    if (!options.record_only) {
      ohdInterface = std::make_shared<OHDInterface>(profile, options.no_hotspot);
      controlServer = std::make_unique<OpenhdControlServer>(ohdInterface);
      if (!ohdInterface->has_real_monitor_mode_cards() &&
          !ohdInterface->has_primary_link()) {
        const std::string detected_cards =
            ohdInterface->describe_discovered_wifi_cards_with_drivers();
        const std::string no_wifi_card_message =
            detected_cards == "none"
                ? "No openhd wifibroadcast card found (no WiFi cards detected)"
                : "No openhd wifibroadcast card found (detected WiFi cards: " +
                      detected_cards + ")";
        startup_errors.push_back(no_wifi_card_message);
      }
      if (!ohdInterface->has_primary_link()) {
        const std::string no_link_message =
            "No functional link detected (WiFi/Microhard/Ethernet)";
        startup_errors.push_back(no_link_message);
        reporter.report_status("no_link", no_link_message, 10000);
      }

      // Telemetry allows changing all settings (even from other modules)
      if (ohdTelemetry) {
        ohdTelemetry->add_settings_generic(ohdInterface->get_all_settings());
      }
    }

    // either one is active, depending on air or ground
    std::string dashboard_camera = "N/A";
    std::unique_ptr<OHDVideoGround> ohd_video_ground = nullptr;
    if (profile.is_ground()) {
      ohd_video_ground =
          std::make_unique<OHDVideoGround>(ohdInterface->get_link_handle());
    }
#ifdef ENABLE_AIR
    std::unique_ptr<OHDVideoAir> ohd_video_air = nullptr;
    std::unique_ptr<openhd::settings::SettingsMavlinkServer> record_settings_server;
    if (profile.is_air) {
      auto cameras = OHDVideoAir::discover_cameras();
      if (!cameras.empty()) dashboard_camera = x_cam_type_to_string(cameras.front().camera_type);
      const bool using_dummy_camera = std::any_of(
          cameras.begin(), cameras.end(),
          [](const XCamera& camera) {
            return camera.camera_type == X_CAM_TYPE_DUMMY_SW;
          });
      if (using_dummy_camera) {
        const std::string dummy_camera_message =
            "No physical camera detected; using dummy camera configuration";
        startup_errors.push_back(dummy_camera_message);
      }
      std::shared_ptr<OHDLink> link_handle = nullptr;
      if (ohdInterface) {
        link_handle = ohdInterface->get_link_handle();
      }
      ohd_video_air = std::make_unique<OHDVideoAir>(
          cameras, link_handle, options.record_only);
      if (ohdTelemetry) {
        // First add camera specific settings (primary & secondary camera)
        auto settings_components = ohd_video_air->get_all_camera_settings();
        ohdTelemetry->add_settings_camera_component(0, settings_components[0]);
        ohdTelemetry->add_settings_camera_component(1, settings_components[1]);
        // Then the rest
        ohdTelemetry->add_settings_generic(ohd_video_air->get_generic_settings());
      } else if (options.record_only) {
        const auto camera_settings=ohd_video_air->get_all_camera_settings();
        record_settings_server=std::make_unique<openhd::settings::SettingsMavlinkServer>(101,
          std::vector<openhd::settings::SettingsMavlinkServer::Component>{
            {100,camera_settings[0]},{101,camera_settings[1]},{191,ohd_video_air->get_generic_settings()}});
      }
    }
#endif  // ENABLE_AIR
    // We do not add any more settings to ohd telemetry - the param set(s) are
    // complete
    if (ohdTelemetry) {
      ohdTelemetry->settings_generic_ready();
      // The camera and generic parameter providers have read the initial plan.
      if (!emulate_monitor_card && !std::getenv("OPENHD_INITIAL_SETTINGS_FILE")) {
        std::error_code error;
        std::filesystem::remove(openhd::INITIAL_PARAMETER_SETTINGS_PATH, error);
        if (error) {
          m_console->warn("Could not remove initial parameter settings: {}",
                          error.message());
        }
      }
      // now telemetry can send / receive data via wifibroadcast
      if (ohdInterface) {
        ohdTelemetry->set_link_handle(ohdInterface->get_link_handle());
      }
    }
    if (startup_errors.empty()) {
      std::cout << green << "OpenHD was successfully started." << reset
                << std::endl;
      reporter.report(openhd::State::Ready);
    } else {
      const auto combined_errors =
          OHDUtil::join_strings(startup_errors, "; ");
      std::cout << red << "OpenHD started with errors:" << reset << std::endl;
      for (const auto& error_message : startup_errors) {
        std::cout << red << " - " << error_message << reset << std::endl;
        m_console->error("Startup issue: {}", error_message);
      }
      reporter.report(openhd::State::Error, combined_errors, 3000);
    }
    openhd::ui::DashboardStatus dashboard;
    dashboard.version = openhd::get_ohd_version_as_string();
    dashboard.image_release = openhd::image_release_row(openhd::get_image_release());
    dashboard.platform = x_platform_type_to_string(platform.platform_type);
    dashboard.camera = dashboard_camera;
    if (ohdInterface) ohdInterface->populate_dashboard_status(dashboard);
    openhd::ui::set_dashboard_status(dashboard);
    // run forever, everything has its own threads. Note that the only way to
    // break out basically is when one of the modules encounters an exception.
    static volatile sig_atomic_t quit = 0;
    signal(SIGINT, [](int) { quit = 1; });
    // https://unix.stackexchange.com/questions/362559/list-of-terminal-generated-signals-eg-ctrl-c-sigint
    signal(SIGTERM, [](int sig) {
      quit = true;
    });
    signal(SIGQUIT, [](int sig) {
      quit = true;
    });
    const auto run_time_begin = std::chrono::steady_clock::now();
    bool terminate_due_to_internal_error = false;
    auto next_indicator_sample = std::chrono::steady_clock::now();
    while (!quit) {
      const auto indicator_now = std::chrono::steady_clock::now();
      if (indicator_now >= next_indicator_sample) {
        next_indicator_sample = indicator_now + std::chrono::seconds(2);
        auto& actions = openhd::LinkActionHandler::instance();
        const auto stats = actions.get_fresh_indicator_stats();
        bool video_active = false, link_active = false;
        if (stats.ready) {
          link_active = stats.telemetry.curr_rx_pps > 0;
          if (options.run_as_air) {
            for (const auto& video : stats.stats_wb_video_air)
              video_active = video_active || video.curr_injected_bitrate > 0;
            // One-way Air transmission is useful even without an uplink.
            link_active = link_active || stats.telemetry.curr_tx_pps > 0;
          } else {
            for (const auto& video : stats.stats_wb_video_ground)
              video_active = video_active || video.curr_incoming_bitrate > 0;
          }
        }
        const bool recording = actions.get_cam_info(0).air_recording_active ||
                               actions.get_cam_info(1).air_recording_active;
        reporter.report_runtime(options.record_only ? "record" : options.run_as_air ? "air" : "ground",
                                options.record_only ? recording : (link_active || video_active),
                                video_active, recording);
      }
      openhd::ui::update_ncurses();
      dashboard_action = openhd::ui::take_dashboard_action();
      if (dashboard_action != openhd::ui::DashboardAction::None) break;
      std::this_thread::sleep_for(openhd::ui::ncurses_active()
          ? std::chrono::milliseconds(100) : std::chrono::milliseconds(2000));
      if (options.run_time_seconds >= 1) {
        if (std::chrono::steady_clock::now() - run_time_begin >=
            std::chrono::seconds(options.run_time_seconds)) {
          m_console->warn("Terminating, exceeded run time {}",
                          options.run_time_seconds);
          // we can just break out any time, usefully for checking memory leaks
          // and more.
          break;
        }
      }
      // A replacement Wave service owns a new set of rings. Let the service
      // manager restart OpenHD instead of submitting into the stale mapping.
      if (ohdInterface && ohdInterface->wave_session_failed()) {
        m_console->error("Wave IPC disconnected, restarting OpenHD");
        terminate_due_to_internal_error = true;
        break;
      }
      if (openhd::TerminateHelper::instance().should_terminate()) {
        m_console->debug("Terminating,reason:{}",
                         openhd::TerminateHelper::instance().terminate_reason());
        terminate_due_to_internal_error = true;
        break;
      }
    }
    // --- terminate openhd, most likely requested by a developer with sigterm
    m_console->debug("Terminating openhd");
    reporter.report(openhd::State::Stopped);
    // Stop any communication between modules, to eliminate any issues created
    // by threads during cleanup
    openhd::LinkActionHandler::instance().disable_all_callables();
    openhd::ExternalDeviceManager::instance().remove_all();
    // dirty, wait a bit to make sure none of those action(s) are called anymore
    std::this_thread::sleep_for(std::chrono::seconds(1));
    // unique ptr would clean up for us, but this way we are a bit more verbose
    // since some of those modules talk to each other, this is a bit prone to
    // failures.
#ifdef ENABLE_AIR
    if (ohd_video_air) {
      m_console->debug("Terminating ohd_video_air - begin");
      ohd_video_air.reset();
      m_console->debug("Terminating ohd_video_air - end");
    }
#endif
    openhd::PluginManager::instance().shutdown();
    if (ohd_video_ground) {
      m_console->debug("Terminating ohd_video_ground- begin");
      ohd_video_ground.reset();
      m_console->debug("Terminating ohd_video_ground - end");
    }
    if (ohdTelemetry) {
      m_console->debug("Terminating ohd_telemetry - begin");
      ohdTelemetry.reset();
      m_console->debug("Terminating ohd_telemetry - end");
    }
    if (ohdInterface) {
      m_console->debug("Terminating ohd_interface - begin");
      ohdInterface.reset();
      m_console->debug("Terminating ohd_interface - end");
    }
    // These firmware launchers start OpenHD without a service supervisor.
    // Re-exec after teardown and keep the launcher's PID valid.
    if (terminate_due_to_internal_error && !quit &&
        (platform.is_x21() ||
         (platform.is_luckfox_pico() &&
          openhd::TerminateHelper::instance().terminate_reason() == "CameraType"))) {
      dashboard_action = openhd::ui::DashboardAction::Restart;
    } else if (terminate_due_to_internal_error) {
      reporter.report(openhd::State::Error);
      openhd::remove_currently_running_file();
      return EXIT_FAILURE;
    }
  } catch (std::exception &ex) {
    openhd::ui::shutdown_ncurses();
    std::cerr << "Error: " << ex.what() << std::endl;
    reporter.report(openhd::State::Error);
    exit(1);
  } catch (...) {
    openhd::ui::shutdown_ncurses();
    std::cerr << "Unknown exception occurred" << std::endl;
    reporter.report(openhd::State::Error);
    exit(1);
  }
  openhd::remove_currently_running_file();
  openhd::ui::shutdown_ncurses();
  if (dashboard_action == openhd::ui::DashboardAction::Restart) {
    if (platform.is_luckfox_pico()) {
      // Start with fresh sockets and device handles while keeping the PID and
      // the firmware launcher's log redirection.
      if (auto* descriptors = opendir("/proc/self/fd")) {
        while (const auto* entry = readdir(descriptors)) {
          char* end = nullptr;
          const auto fd = std::strtol(entry->d_name, &end, 10);
          if (*end == '\0' && fd > STDERR_FILENO)
            fcntl(static_cast<int>(fd), F_SETFD, FD_CLOEXEC);
        }
        closedir(descriptors);
      }
    }
    execv("/proc/self/exe", argv);
    std::cerr << "Unable to restart OpenHD\n";
    return EXIT_FAILURE;
  }
  if (dashboard_action == openhd::ui::DashboardAction::Shutdown) {
    openhd::reboot::systemctl_shutdown();
  }
  return 0;
}
