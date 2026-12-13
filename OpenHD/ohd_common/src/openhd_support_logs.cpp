#include "openhd_support_logs.h"
#include "openhd_spdlog.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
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
