#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>

#include "camera_discovery.h"
#include "thermal_controls.h"

namespace fs = std::filesystem;
using namespace openhd::discovery;

#define CHECK(condition)                                    \
  do {                                                      \
    if (!(condition)) throw std::runtime_error(#condition); \
  } while (false)

int main() {
  char temp[] = "/tmp/openhd-cameras-XXXXXX";
  CHECK(mkdtemp(temp));
  const fs::path root(temp);
  struct Cleanup {
    fs::path path;
    ~Cleanup() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  } cleanup{root};
  CHECK(video_nodes(root / "absent").empty());
  for (const char* name :
       {"video10", "video2", "video0", "video", "video-1", "video1-meta",
        "video3.bak", "video04", "video99999999999999999999", "v4l-subdev1"})
    std::ofstream(root / name).put('x');
  CHECK(video_nodes(root) == std::vector<int>({0, 2, 10}));

  constexpr auto usb = Family::Generic, ir = Family::InfiRay,
                 flir = Family::Flir;
  CHECK(identify("FLIR Vue") == flir && identify("Boson 320") == flir);
  CHECK(identify("iNFiRaY T2") == ir && identify("") == usb);
  CHECK(assign({}, {}).empty());
  CHECK(!assign({usb}, {}).at(0));
  Inventory cameras{
      {10, "usb-b", "", usb}, {3, "usb-a", "", usb}, {2, "usb-a", "", usb}};
  auto slots = assign({usb, usb}, cameras);
  CHECK(slots[0]->node == 2 && slots[1]->node == 10);
  cameras.erase(cameras.begin());
  slots = assign({usb, usb}, cameras);
  CHECK(slots[0]->node == 2 && !slots[1]);
  cameras.push_back({1, "usb-c", "FLIR", flir});
  slots = assign({usb, flir}, cameras);
  CHECK(slots[0]->node == 2 && slots[1]->node == 1);
  slots = assign({usb, usb}, cameras);
  CHECK(slots[0]->node == 2 && slots[1]->node == 1);
  Inventory early{{2, "usb-a", "Webcam", usb}};
  CHECK(!ready({ir}, assign({ir}, early)));
  slots = assign({ir, usb}, early);
  CHECK(!slots[0] && slots[1]->node == 2);
  early.push_back({9, "usb-z", "InfiRay", ir});
  slots = assign({ir, usb}, early);
  CHECK(ready({ir, usb}, slots) && slots[0]->node == 9 && slots[1]->node == 2);
  CHECK(!assign({ir}, {{4, "loop", "FLIR", flir}})[0]);
  slots = assign({usb, usb},
                 {{5, "", "", usb}, {5, "", "", usb}, {7, "", "", usb}});
  CHECK(slots[0]->node == 5 && slots[1]->node == 7);
  CHECK(!assign({usb}, {{-1, "usb-b", "", usb}})[0]);

  const auto attach = [&](const char* name, const char* vendor,
                          const char* product) {
    fs::create_directory(root / name);
    std::ofstream(root / name / "idVendor") << vendor << '\n';
    std::ofstream(root / name / "idProduct") << product << '\n';
  };
  ThermalScan scan;
  attach("wrong", "1111", "0011");
  fs::create_directory(root / "missing-attributes");
  CHECK(scan.newly_present(root).empty());
  attach("flir", "09cb", "1996");
  CHECK(scan.newly_present(root) == std::vector<Service>{Service::FlirOne});
  CHECK(scan.newly_present(root).empty());
  attach("seek", "289d", "0010");
  CHECK(scan.newly_present(root) == std::vector<Service>{Service::Seek});
  attach("pro", "289d", "0011");
  CHECK(scan.newly_present(root).empty());
  ThermalScan both;
  CHECK(both.newly_present(root) ==
        std::vector<Service>({Service::FlirOne, Service::SeekPro}));
  CHECK(both.newly_present(root).empty());

  const auto settings = root / "etc" / "seekthermal.conf";
  auto read = [&] {
    std::ifstream input(settings);
    return std::string(std::istreambuf_iterator<char>{input}, {});
  };
  CHECK(prepare_seek(settings, Service::Seek));
  CHECK(read().find("SeekModel=seek\nFPS=7\n") != std::string::npos);
  CHECK(prepare_seek(settings, Service::SeekPro));
  CHECK(read().find("SeekModel=seekpro\nFPS=15\n") != std::string::npos);
  std::ofstream(settings) << "DeviceNode=/dev/video27\n";
  CHECK(prepare_seek(settings, Service::Seek) &&
        read() == "DeviceNode=/dev/video27\n");
  fs::remove(settings);
  fs::create_symlink(root / "unrelated", settings);
  CHECK(!prepare_seek(settings, Service::Seek) &&
        !fs::exists(root / "unrelated"));
  CHECK(!openhd::thermal::valid_palette(-1) &&
        openhd::thermal::valid_palette(34817));
  std::cout << "USB selection, thermal services and Seek settings passed\n";
}
