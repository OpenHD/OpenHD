#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace openhd::discovery {
enum class Family { Generic, InfiRay, Flir };
struct Endpoint {
  int node;
  std::string bus;
  std::string label;
  Family family;
};
using Inventory = std::vector<Endpoint>;
using Assignment = std::vector<std::optional<Endpoint>>;

// Input order is the order of configured USB slots, excluding CSI and IP.
Assignment assign(const std::vector<Family>& requests, Inventory inventory);
bool ready(const std::vector<Family>& requests, const Assignment& slots);
Assignment discover(const std::vector<Family>& requests, bool thermal_services);

std::vector<int> video_nodes(const std::filesystem::path& directory);
Family identify(std::string label);

enum class Service { FlirOne, Seek, SeekPro };
class ThermalScan {
 public:
  std::vector<Service> newly_present(const std::filesystem::path& usb_root);

 private:
  bool flir_started_ = false;
  bool seek_started_ = false;
};

// Only create or update the standard helper defaults. Preserve custom files.
bool prepare_seek(const std::filesystem::path& path, Service model);
}  // namespace openhd::discovery
