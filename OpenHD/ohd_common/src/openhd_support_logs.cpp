#include "openhd_support_logs.h"
#include "openhd_spdlog.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <vector>
#ifdef OPENHD_SUPPORT_ZLIB
#include <zlib.h>
#endif

namespace openhd::log {
namespace {
constexpr std::size_t packedLimit = 96 * 1024;
constexpr std::size_t maxSourceBytes = 256 * 1024;
struct Section {
  const char* title;
  std::string text;
  bool truncated = false;
};

// Each command is fixed by OpenHD. Requests cannot supply paths or arguments.
Section command_section(const char* title, const char* command) {
  Section section{title, {}};
  auto* pipe = popen(command, "r");
  if (!pipe) return section;
  std::array<char, 8192> chunk{};
  while (const auto count = fread(chunk.data(), 1, chunk.size(), pipe)) {
    section.text.append(chunk.data(), count);
    if (section.text.size() > maxSourceBytes + chunk.size()) {
      section.text.erase(0, section.text.size() - maxSourceBytes);
      section.truncated = true;
    }
  }
  const auto status = pclose(pipe);
  if (status != 0 && !section.text.empty())
    section.text.append("\n[Command failed or timed out. Output may be incomplete.]\n");
  return section;
}

void append_log_tail(Section& section, const std::filesystem::path& path) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) return;
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) return;
  const auto size = input.tellg();
  if (size <= 0) return;
  const auto count = std::min<std::streamoff>(size, 24 * 1024);
  std::string text(static_cast<std::size_t>(count), '\0');
  input.seekg(-count, std::ios::end);
  input.read(text.data(), count);
  text.resize(static_cast<std::size_t>(input.gcount()));
  section.text += "\n" + path.filename().string() + "\n";
  if (count < size) section.text += "[Older entries omitted]\n";
  section.text += text;
}

std::string render(const std::array<Section, 5>& sections, std::size_t limit) {
  std::string result = "OpenHD support diagnostics\n";
  for (const auto& section : sections) {
    result += "\n===== " + std::string(section.title) + " =====\n";
    if (section.text.empty()) {
      result += "[Unavailable on this device]\n";
      continue;
    }
    auto start = section.text.size() > limit ? section.text.size() - limit : 0;
    if (start || section.truncated) result += "[Older entries omitted to fit the support bundle]\n";
    if (start) {
      const auto newline = section.text.find('\n', start);
      if (newline != std::string::npos && newline - start < 1024) start = newline + 1;
    }
    result.append(section.text, start);
    result += '\n';
  }
  return result;
}
}

std::string format_usb_diagnostics(const std::string& sysfs, const std::string& kernel) {
  namespace fs = std::filesystem;
  struct Bus {
    std::string controller;
    std::string platform_controller;
    std::string description;
    std::vector<std::string> devices;
    std::vector<std::string> events;
  };
  const auto read = [](const fs::path& path) {
    std::ifstream input(path);
    std::string value;
    std::getline(input, value);
    value.resize(std::min<std::size_t>(value.size(), 80));
    for (auto& ch : value) {
      if (static_cast<unsigned char>(ch) < 32 || ch == 127) ch = ' ';
    }
    return value;
  };
  const auto speed = [&](const fs::path& path) {
    const auto value = read(path / "speed");
    return value.empty() ? std::string("speed unavailable") : value + " Mb/s";
  };
  static const std::regex root_name(R"(usb([0-9]+))");
  static const std::regex port_name(R"(([0-9]+)-[0-9]+(\.[0-9]+)*)");
  std::map<std::string, Bus> buses;
  std::map<std::string, std::string> devices;
  std::error_code error;
  for (fs::directory_iterator it(sysfs, error), end; !error && it != end; it.increment(error)) {
    const auto path = it->path();
    const auto name = path.filename().string();
    std::smatch match;
    if (std::regex_match(name, match, root_name)) {
      std::error_code path_error;
      const auto controller = fs::canonical(path, path_error).parent_path();
      auto driver = controller.empty() ? std::string{} :
          fs::read_symlink(controller / "driver", path_error).filename().string();
      if (driver.empty()) driver = read(path / "product");
      auto& bus = buses[match[1].str()];
      bus.controller = controller.filename().string();
      if (bus.controller.compare(0, 9, "xhci-hcd.") == 0)
        bus.platform_controller = controller.parent_path().filename().string();
      bus.description = bus.platform_controller.empty() ? bus.controller :
          bus.platform_controller + " / " + bus.controller;
      if (!driver.empty()) bus.description += " (" + driver + ")";
      if (!bus.description.empty()) bus.description += " | ";
      bus.description += speed(path);
    } else if (std::regex_match(name, match, port_name)) {
      const auto vendor = read(path / "idVendor");
      const auto product_id = read(path / "idProduct");
      if (vendor.empty() || product_id.empty()) continue;
      auto product = read(path / "product");
      const bool hub = read(path / "bDeviceClass") == "09";
      if (hub) product = product.empty() ? "Hub" : "Hub: " + product;
      if (!product.empty()) product += " ";
      const auto negotiated = speed(path);
      auto description = product + "(" + vendor + ":" + product_id + ") | " + negotiated;
      if (hub && (negotiated == "12 Mb/s" || negotiated == "1.5 Mb/s"))
        description += " [Limits downstream devices to " + negotiated + "]";
      devices.emplace(name, std::move(description));
    }
  }
  for (const auto& [port, description] : devices) {
    auto bus = buses.find(port.substr(0, port.find('-')));
    if (bus != buses.end()) bus->second.devices.push_back("  " + port + "  " + description);
  }

  static const std::regex port_event(R"(\b(?:usb|hub) (?:usb)?([0-9]+)-(?:port)?[0-9]+\b)", std::regex::icase);
  static const std::regex usb_event(
      R"(\b(?:usb|usb[234]|usb[23]?phy|u2phy|xhci|ehci|ohci|dwc2|dwc3|hub|combphy)\b)",
      std::regex::icase);
  static const std::regex issue(
      R"(error|fail|disconnect|reset|over.current|timed? out|timeout|stall|illegal mode|not responding|not running at top speed|unable|cannot|can.t|not accept|disabled by hub)",
      std::regex::icase);
  std::vector<std::string> unassigned;
  const auto add_event = [](auto& events, const std::string& line) {
    if (events.size() == 5) events.erase(events.begin());
    events.push_back("    " + line);
  };
  for (std::size_t start = 0; start < kernel.size();) {
    const auto newline = kernel.find('\n', start);
    const auto length = newline == std::string::npos ? kernel.size() - start : newline - start;
    const auto line = kernel.substr(start, std::min<std::size_t>(length, 220));
    start += length + 1;
    if (!std::regex_search(line, usb_event) || !std::regex_search(line, issue)) continue;
    std::smatch match;
    if (std::regex_search(line, match, port_event)) {
      auto bus = buses.find(match[1].str());
      if (bus != buses.end()) {
        add_event(bus->second.events, line);
        continue;
      }
    }
    bool assigned = false;
    for (auto& [number, bus] : buses) {
      if ((!bus.controller.empty() && line.find(bus.controller + ":") != std::string::npos) ||
          (!bus.platform_controller.empty() && line.find(bus.platform_controller + ":") != std::string::npos)) {
        add_event(bus.events, line);
        assigned = true;
      }
    }
    if (!assigned) add_event(unassigned, line);
  }

  std::string result = "OpenHD USB diagnostics\n";
  if (buses.empty()) result += "USB controllers unavailable in sysfs.\n";
  if (kernel.empty()) result += "Kernel USB history unavailable.\n";
  for (const auto& [number, bus] : buses) {
    if (result.size() > 9000) {
      result += "\n[Additional USB buses omitted]\n";
      break;
    }
    result += "\nUSB bus " + number + " | " + bus.description + "\n";
    for (std::size_t i = 0; i < std::min<std::size_t>(12, bus.devices.size()); ++i)
      result += bus.devices[i] + "\n";
    if (bus.devices.empty()) result += "  No attached devices\n";
    if (bus.devices.size() > 12) result += "  [Additional devices omitted]\n";
    if (!bus.events.empty()) {
      result += "  Recent kernel events\n";
      for (const auto& event : bus.events) result += event + "\n";
    } else if (!kernel.empty()) {
      result += "  No recent USB errors or resets in the available kernel log\n";
    }
  }
  if (!unassigned.empty()) {
    result += "\nUSB events with no matching bus (including PHY or disconnected controller)\n";
    for (const auto& event : unassigned) result += event + "\n";
  }
  return result;
}

std::string collect_usb_diagnostics() {
  auto kernel = command_section("dmesg",
      "command -v timeout >/dev/null && LC_ALL=C timeout 2 dmesg 2>/dev/null");
  if (kernel.text.empty()) {
    kernel = command_section("kernel journal",
        "command -v timeout >/dev/null && LC_ALL=C timeout 2 journalctl -k -b --no-pager -n 1200 2>/dev/null");
  }
  if (kernel.text.empty()) {
    kernel = command_section("system log",
        "command -v timeout >/dev/null && LC_ALL=C timeout 2 logread 2>/dev/null");
  }
  return format_usb_diagnostics("/sys/bus/usb/devices", kernel.text);
}

std::string collect_support_logs() {
  auto journal = command_section("System journal (current boot, up to 2,500 entries)",
      "command -v timeout >/dev/null && LC_ALL=C timeout 3 journalctl -b --no-pager -o short-iso -n 2500 2>/dev/null");
  auto kernel = command_section("Kernel messages (dmesg)",
      "command -v timeout >/dev/null && LC_ALL=C timeout 3 dmesg 2>/dev/null");
  auto syslog = command_section("System log (logread)",
      "command -v timeout >/dev/null && LC_ALL=C timeout 3 logread 2>/dev/null");
  Section persisted{"OpenHD log files (current and previous rotation)", {}};
  if (persistent_logging_enabled()) {
    const auto directory = std::filesystem::path(persistent_log_directory());
    for (const auto* name : {"openhd", "camera", "power", "other"}) {
      append_log_tail(persisted, directory / (std::string(name) + ".1.log"));
      append_log_tail(persisted, directory / (std::string(name) + ".log"));
    }
  }
  std::array<Section, 5> sections{
      std::move(journal), std::move(kernel), std::move(syslog), std::move(persisted),
      Section{"OpenHD process log", support_log_snapshot()}};
  // Avoid exporting common credential fields even over a direct LAN session.
  static const std::regex credentials(
      R"((.*\b(password|passwd|passphrase|authorization|cookie|(access|refresh)[ _-]?token|(api|private|encryption)[ _-]?key)\b.*))",
      std::regex::icase);
  for (auto& section : sections) {
    auto text = std::move(section.text);
    section.text.clear();
    for (std::size_t start = 0; start < text.size();) {
      const auto newline = text.find('\n', start);
      const auto end = newline == std::string::npos ? text.size() : newline;
      const auto length = end - start;
      if (length > 4096 || std::regex_match(text.begin() + start, text.begin() + end, credentials))
        section.text += "[Long or credential-related line omitted]\n";
      else
        section.text.append(text, start, length).push_back('\n');
      start = end + 1;
    }
  }
#ifdef OPENHD_SUPPORT_ZLIB
  for (auto limit = maxSourceBytes; limit >= 32 * 1024; limit /= 2) {
    const auto text = render(sections, limit);
    // qUncompress expects a big-endian size followed by a zlib stream.
    std::string compressed(packedLimit, '\0');
    auto size = static_cast<uLongf>(compressed.size() - 4);
    if (compress2(reinterpret_cast<Bytef*>(compressed.data() + 4), &size,
                  reinterpret_cast<const Bytef*>(text.data()), text.size(), Z_BEST_SPEED) != Z_OK) continue;
    for (int i = 0; i < 4; ++i) compressed[i] = static_cast<char>(text.size() >> (24 - 8 * i));
    compressed.resize(size + 4);
    return compressed;
  }
#endif
  // Older embedded SDKs without zlib still export all available log sources.
  return render(sections, 18 * 1024);
}
}
