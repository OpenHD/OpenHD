#include "camera_discovery.h"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <iterator>
#include <set>
#include <utility>

namespace openhd::discovery {
namespace fs = std::filesystem;

std::vector<int> video_nodes(const fs::path& directory) {
  std::vector<int> nodes;
  std::error_code ec;
  for (fs::directory_iterator it(directory, ec), end; !ec && it != end;
       it.increment(ec)) {
    const auto name = it->path().filename().string();
    if (name.compare(0, 5, "video") != 0 || name.size() == 5 ||
        (name.size() > 6 && name[5] == '0'))
      continue;
    int number;
    const auto last = name.data() + name.size();
    const auto result = std::from_chars(name.data() + 5, last, number);
    if (result.ec == std::errc{} && result.ptr == last && number >= 0 &&
        name[5] != '-')
      nodes.push_back(number);
  }
  std::sort(nodes.begin(), nodes.end());
  return nodes;
}

Family identify(std::string label) {
  std::transform(label.begin(), label.end(), label.begin(),
                 [](unsigned char ch) { return std::tolower(ch); });
  if (label.find("infiray") != std::string::npos) return Family::InfiRay;
  if (label.find("flir") != std::string::npos ||
      label.find("boson") != std::string::npos)
    return Family::Flir;
  return Family::Generic;
}

Assignment assign(const std::vector<Family>& requests, Inventory inventory) {
  std::sort(inventory.begin(), inventory.end(),
            [](const auto& a, const auto& b) { return a.node < b.node; });
  Assignment slots(requests.size());
  std::set<int> nodes;
  std::set<std::string> buses;
  auto take = [&](size_t i, bool exact) {
    for (const auto& device : inventory) {
      if (device.node < 0 || nodes.count(device.node) ||
          (!device.bus.empty() && buses.count(device.bus)))
        continue;
      if (exact && device.family != requests[i]) continue;
      if (!exact && requests[i] != Family::Generic &&
          device.family != Family::Generic)
        continue;
      slots[i] = device;
      nodes.insert(device.node);
      if (!device.bus.empty()) buses.insert(device.bus);
      break;
    }
  };
  // Reserve named thermal devices before a generic slot can consume them.
  for (size_t i = 0; i < requests.size(); ++i)
    if (requests[i] != Family::Generic) take(i, true);
  // A single unknown camera belongs to a generic slot if one was requested.
  for (size_t i = 0; i < requests.size(); ++i)
    if (requests[i] == Family::Generic) take(i, true);
  // Unlabelled grabbers use numeric order. Never substitute a different
  // identified thermal family for a specific request.
  for (size_t i = 0; i < requests.size(); ++i)
    if (!slots[i]) take(i, false);
  return slots;
}

// Do not finish early if a late thermal camera could replace an ambiguous
// match. At the deadline the caller can use the best available assignment.
bool ready(const std::vector<Family>& requests, const Assignment& slots) {
  if (slots.size() != requests.size()) return false;
  for (size_t i = 0; i < requests.size(); ++i) {
    if (!slots[i] ||
        (requests[i] != Family::Generic && slots[i]->family != requests[i]))
      return false;
  }
  return true;
}

namespace {
std::string attribute(const fs::path& path) {
  std::ifstream input(path);
  std::string value;
  input >> value;
  return value;
}
std::string seek_defaults(Service model) {
  const std::string preset =
      model == Service::SeekPro ? "seekpro\nFPS=15" : "seek\nFPS=7";
  return "DeviceNode=/dev/video4\nSeekModel=" + preset +
         "\nSeekColormap=11\nSeekRotate=11\n";
}
}  // namespace

std::vector<Service> ThermalScan::newly_present(const fs::path& root) {
  bool flir = false, compact = false, pro = false;
  std::error_code ec;
  for (fs::directory_iterator it(root, ec), end; !ec && it != end;
       it.increment(ec)) {
    const auto vendor = attribute(it->path() / "idVendor");
    if (vendor != "09cb" && vendor != "289d") continue;
    const auto product = attribute(it->path() / "idProduct");
    if (vendor == "09cb")
      flir |= product == "1996";
    else {
      compact |= product == "0010";
      pro |= product == "0011";
    }
  }
  std::vector<Service> actions;
  if (flir && !std::exchange(flir_started_, true))
    actions.push_back(Service::FlirOne);
  if ((compact || pro) && !std::exchange(seek_started_, true))
    actions.push_back(pro ? Service::SeekPro : Service::Seek);
  return actions;
}

bool prepare_seek(const fs::path& path, Service model) {
  if (model == Service::FlirOne) return false;
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (ec) return false;
  const auto desired = seek_defaults(model);
  const auto status = fs::symlink_status(path, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) return false;
  if (fs::exists(status)) {
    if (!fs::is_regular_file(status)) return false;
    std::ifstream input(path);
    if (!input) return false;
    const std::string existing(std::istreambuf_iterator<char>{input}, {});
    if (existing == desired) return true;
    if (existing.empty()) return false;
    if (existing != seek_defaults(Service::Seek) &&
        existing != seek_defaults(Service::SeekPro))
      return true;
  }
  // Publish a complete driver file, even if the disk fills during startup.
  auto temporary = path.string() + ".XXXXXX";
  const int fd = mkstemp(temporary.data());
  if (fd < 0) return false;
  const auto written = write(fd, desired.data(), desired.size());
  const int closed = close(fd);
  if (closed == 0 && written == static_cast<ssize_t>(desired.size())) {
    fs::rename(temporary, path, ec);
    if (!ec) return true;
  }
  fs::remove(temporary, ec);
  return false;
}
}  // namespace openhd::discovery
