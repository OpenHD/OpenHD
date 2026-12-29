#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

#include "camera_discovery.h"
#include "openhd_spdlog.h"
#include "openhd_spdlog_include.h"
#include "openhd_util.h"
#include "openhd_util_async.h"
#include "thermal_controls.h"
#include "v4l2_camera_selection.h"

namespace {
struct VideoNode {
  explicit VideoNode(int number, int mode)
      : fd(open(("/dev/video" + std::to_string(number)).c_str(),
                mode | O_CLOEXEC | O_NONBLOCK)) {}
  ~VideoNode() {
    if (fd >= 0) close(fd);
  }
  VideoNode(const VideoNode&) = delete;
  VideoNode& operator=(const VideoNode&) = delete;

  bool call(unsigned long request, void* data) const {
    if (fd < 0) return false;
    int result;
    do {
      result = ioctl(fd, request, data);
    } while (result < 0 && errno == EINTR);
    return result == 0;
  }
  int fd;
};

#ifdef ENABLE_USB_CAMERAS
template <size_t N>
std::string text(const unsigned char (&bytes)[N]) {
  return {reinterpret_cast<const char*>(bytes),
          strnlen(reinterpret_cast<const char*>(bytes), N)};
}

// v4l2src negotiates the actual size and interval. Requiring discrete modes
// here would discard continuous/stepwise drivers and some loopback sources.
bool supports_raw(const VideoNode& node, v4l2_buf_type type) {
  for (unsigned index = 0; index < 256; ++index) {
    v4l2_fmtdesc fmt{};
    fmt.type = type;
    fmt.index = index;
    if (!node.call(VIDIOC_ENUM_FMT, &fmt)) break;
    if (fmt.flags & V4L2_FMT_FLAG_COMPRESSED) continue;
    switch (fmt.pixelformat) {
      case V4L2_PIX_FMT_YUYV:
      case V4L2_PIX_FMT_UYVY:
      case V4L2_PIX_FMT_YVYU:
      case V4L2_PIX_FMT_VYUY:
      case V4L2_PIX_FMT_GREY:
      case V4L2_PIX_FMT_Y16:
      case V4L2_PIX_FMT_NV12:
      case V4L2_PIX_FMT_NV21:
      case V4L2_PIX_FMT_NV12M:
      case V4L2_PIX_FMT_NV21M:
      case V4L2_PIX_FMT_YUV420:
      case V4L2_PIX_FMT_YVU420:
      case V4L2_PIX_FMT_YUV420M:
      case V4L2_PIX_FMT_YUV422P:
      case V4L2_PIX_FMT_RGB24:
      case V4L2_PIX_FMT_BGR24:
      case V4L2_PIX_FMT_RGB565:
      case V4L2_PIX_FMT_RGB32:
      case V4L2_PIX_FMT_BGR32:
      case V4L2_PIX_FMT_XBGR32:
      case V4L2_PIX_FMT_ABGR32:
      case V4L2_PIX_FMT_XRGB32:
      case V4L2_PIX_FMT_ARGB32:
        return true;
    }
  }
  return false;
}

openhd::discovery::Inventory inventory() {
  using namespace openhd::discovery;
  Inventory result;
  for (int id : video_nodes("/dev")) {
    VideoNode node(id, O_RDONLY);
    v4l2_capability cap{};
    if (!node.call(VIDIOC_QUERYCAP, &cap)) continue;
    const auto bus = text(cap.bus_info), driver = text(cap.driver);
    if (!openhd::v4l2::is_usb_or_loopback(bus, driver)) continue;
    const auto flags = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                           ? cap.device_caps
                           : cap.capabilities;
    if (!(flags & (V4L2_CAP_STREAMING | V4L2_CAP_READWRITE))) continue;
    if (!((flags & V4L2_CAP_VIDEO_CAPTURE) &&
          supports_raw(node, V4L2_BUF_TYPE_VIDEO_CAPTURE)) &&
        !((flags & V4L2_CAP_VIDEO_CAPTURE_MPLANE) &&
          supports_raw(node, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)))
      continue;
    const auto label = text(cap.card);
    result.push_back({id, bus, label, identify(label)});
  }
  return result;
}

void activate(openhd::discovery::Service service) {
  using namespace openhd::discovery;
  const bool seek = service != Service::FlirOne;
  if (seek && !prepare_seek("/etc/openhd/seekthermal.conf", service)) {
    openhd::log::get_default()->warn("Seek driver settings unavailable");
    return;
  }
  OHDUtil::run_command(
      "systemctl", {"--no-block", "start", seek ? "seekthermal" : "flirone"});
}
#endif
}  // namespace

namespace openhd::discovery {
Assignment discover(const std::vector<Family>& requests,
                    bool thermal_services) {
  if (requests.empty()) return {};
#ifdef ENABLE_USB_CAMERAS
  using namespace std::chrono;
  const auto deadline = steady_clock::now() + seconds(10);
  ThermalScan thermal;
  for (;;) {
    if (thermal_services) {
      for (auto service : thermal.newly_present("/sys/bus/usb/devices"))
        activate(service);
    }
    auto slots = assign(requests, inventory());
    const auto now = steady_clock::now();
    if (now >= deadline || ready(requests, slots)) return slots;
    std::this_thread::sleep_until(std::min(deadline, now + milliseconds(500)));
  }
#else
  (void)thermal_services;
  return Assignment(requests.size());
#endif
}
}  // namespace openhd::discovery

void openhd::thermal::apply_palette(int node, int palette) {
  if (node < 0 || !valid_palette(palette)) return;
  openhd::AsyncHandle::instance().execute_async("INFIRAY", [node, palette] {
    VideoNode camera(node, O_RDWR);
    v4l2_control control{};
    control.id = V4L2_CID_ZOOM_ABSOLUTE;
    control.value = palette;
    if (!camera.call(VIDIOC_S_CTRL, &control))
      openhd::log::get_default()->warn(
          "Cannot set thermal palette on /dev/video{}", node);
  });
}
