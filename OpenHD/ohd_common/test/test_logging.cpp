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

#include "openhd_spdlog.h"
#include "openhd_spdlog_include.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

#include "config_paths.h"
#include "../../ohd_interface/src/devourer_log.h"

namespace {
bool contains(const std::filesystem::path& path, const char* message) {
  std::ifstream file(path);
  const std::string contents{std::istreambuf_iterator<char>(file),
                             std::istreambuf_iterator<char>()};
  return contents.find(message) != std::string::npos;
}
bool check_devourer_failures(const std::filesystem::path& root) {
  using openhd::log::prepare_devourer_log;
  const auto dir = root / "sparse";
  const auto active = dir / "devourer.log";
  const auto backup = dir / "devourer.log.1";
  // A trailing slash and an explicit current directory are valid.
  if (prepare_devourer_log(dir / "." / "").empty()) return false;
  if (!prepare_devourer_log(root / std::string(512, 'x')).empty()) return false;
  std::ofstream(active) << "keep";
  std::filesystem::create_hard_link(active, dir / "link");
  if (!prepare_devourer_log(dir).empty()) return false;
  std::filesystem::remove(dir / "link");
  std::filesystem::resize_file(active, 10 * 1024 * 1024);
  // A missing generation is fine, but never overwrite a directory.
  std::filesystem::create_directory(dir / "devourer.log.3");
  std::ofstream(dir / "devourer.log.2") << "archive";
  if (!prepare_devourer_log(dir).empty() || !contains(active, "keep")) return false;
  std::filesystem::remove(dir / "devourer.log.3");
  if (prepare_devourer_log(dir) != active.string()) return false;
  return contains(backup, "keep") && contains(dir / "devourer.log.3", "archive");
}

bool check_devourer_rotation(const std::filesystem::path& root) {
  using openhd::log::prepare_devourer_log;
  const auto dir = root / "rotation";
  const auto active = dir / "devourer.log";
  if (!prepare_devourer_log("relative").empty() ||
      !prepare_devourer_log(root / "..").empty() ||
      prepare_devourer_log(dir) != active.string()) return false;
  std::ofstream(active) << "original";
  if (prepare_devourer_log(dir) != active.string() ||
      !contains(active, "original")) return false;
  std::filesystem::resize_file(active, 10 * 1024 * 1024);
  std::ofstream(dir / "devourer.log.1") << "first";
  std::ofstream(dir / "devourer.log.2") << "second";
  std::ofstream(dir / "devourer.log.3") << "expired";
  if (prepare_devourer_log(dir) != active.string() ||
      std::filesystem::exists(active) ||
      !contains(dir / "devourer.log.1", "original") ||
      !contains(dir / "devourer.log.2", "first") ||
      !contains(dir / "devourer.log.3", "second")) return false;
  std::filesystem::create_symlink("devourer.log.1", active);
  std::filesystem::create_directory_symlink(dir, root / "alias");
  return prepare_devourer_log(dir).empty() &&
         prepare_devourer_log(root / "alias").empty();
}
}  // namespace

int main(int argc, char *argv[]) {
  // Optional expectation allows testing build/image defaults in fresh processes
  // without forcing logging on through OPENHD_PERSISTENT_LOG_DIR.
  if (const char* recordings = std::getenv("OPENHD_TEST_RECORDINGS_DIR")) {
    setVideoPath(recordings);
    char scratch[] = "/tmp/openhd-log-test-XXXXXX";
    if (!::mkdtemp(scratch)) return 1;
    const auto root = std::filesystem::canonical(scratch);
    const bool passed = check_devourer_rotation(root) && check_devourer_failures(root);
    std::filesystem::remove_all(scratch);
    if (!passed) return 1;
  }
  openhd::log::initialize_persistent_logging();
  if (argc > 1 && openhd::log::persistent_logging_enabled() !=
                      (std::string(argv[1]) == "enabled")) {
    std::cerr << "Unexpected persistent logging default\n";
    return 1;
  }
  const bool enabled = openhd::log::persistent_logging_enabled();
  const auto directory = std::filesystem::path(openhd::log::persistent_log_directory());
  if (const char* recordings = std::getenv("OPENHD_TEST_RECORDINGS_DIR")) {
    if (directory != std::filesystem::path(recordings) / "logs" / "openhd") {
      std::cerr << "Logs do not use the recordings directory\n";
      return 1;
    }
  }
  openhd::log::get_default()->debug("OpenHD category debug");
  openhd::log::get_default()->warn("OpenHD category warning");
  openhd::log::create_or_get("camera_test")->info("Camera category message");
  openhd::log::create_or_get("telemetry_test")->info("Other category message");
  openhd::log::create_or_get("power")->info("Power readback diagnostic");
  if (openhd::log::persistent_logging_enabled()) {
    bool listener_saw_stop = false;
    bool listener_saw_start = false;
    const auto listener = openhd::log::add_persistent_logging_listener(
        [&](bool enabled) {
          listener_saw_start = listener_saw_start || enabled;
          listener_saw_stop = listener_saw_stop || !enabled;
        });
    if (!openhd::log::set_persistent_logging_enabled(false, false)) return 1;
    openhd::log::create_or_get("camera_test")->warn("MUST_NOT_BE_SAVED");
    openhd::log::create_or_get("power")->warn("POWER_MUST_NOT_BE_SAVED");
    if (!openhd::log::set_persistent_logging_enabled(true, false)) return 1;
    openhd::log::create_or_get("camera_test")->info("Runtime restart message");
    openhd::log::create_or_get("power")->info("Power logging restarted");
    openhd::log::remove_persistent_logging_listener(listener);
    if (!listener_saw_stop || !listener_saw_start) return 1;
  }
  spdlog::shutdown();
  if (enabled &&
      (!contains(directory / "openhd.log", "OpenHD category debug") ||
       !contains(directory / "camera.log", "Camera category message") ||
       !contains(directory / "other.log", "Other category message") ||
       !contains(directory / "camera.log", "Runtime restart message") ||
       !contains(directory / "power.log", "Power readback diagnostic") ||
       !contains(directory / "power.log", "Power logging restarted") ||
       contains(directory / "camera.log", "Power readback diagnostic") ||
       contains(directory / "power.log", "POWER_MUST_NOT_BE_SAVED") ||
       contains(directory / "camera.log", "MUST_NOT_BE_SAVED"))) {
    std::cerr << "Persistent log contents do not match runtime controls\n";
    return 1;
  }
  return 0;
}
