#include "zero3w_isp_controls.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <fcntl.h>
#include <fstream>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "include_json.hpp"

namespace zero3w_isp {
namespace {
using nlohmann::json;

constexpr char socket_path[] = "/tmp/UNIX.domain0";
constexpr std::array<uint8_t, 4> magic{'R', 0xaa, 0xff, 'K'};
constexpr char exposure[] = "/uapi/0/ae_uapi/expsw_attr";
constexpr char wb_mode[] = "/uapi/0/awb_uapi/mode";
constexpr char gamma_curve[] = "/agamma_calib_v10/GammaTuningPara/Gamma_curve";

struct PacketHeader {
  std::array<uint8_t, 4> signature = magic;
  int32_t command = 0;
  int32_t status = 0;
  uint32_t sequence = 0;
  uint32_t payload_size = 0;
  uint32_t packet_size = 0;
};
static_assert(sizeof(PacketHeader) == 24);

class IspConnection {
 public:
  IspConnection() {
    if (fd_ < 0) return;
    const timeval timeout{0, 500000};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::copy_n(socket_path, sizeof(socket_path), address.sun_path);
    connected_ = connect(fd_, reinterpret_cast<sockaddr*>(&address),
                         sizeof(address)) == 0;
    // The ISP daemon runs as root. Reject other listeners on the vendor path.
    ucred peer{};
    socklen_t size = sizeof(peer);
    connected_ = connected_ &&
        getsockopt(fd_, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 &&
        peer.uid == 0 && fcntl(fd_, F_SETFL, 0) == 0;
  }

  ~IspConnection() {
    if (fd_ >= 0) close(fd_);
  }

  bool connected() const { return connected_; }

  json get(const std::string& path) {
    if (!send_request(1, json::array({{{"path", path}}}))) return {};
    PacketHeader reply;
    if (!receive(&reply, sizeof(reply)) || reply.signature != magic ||
        reply.command != 1 || reply.status || !reply.payload_size ||
        reply.payload_size > 65536 || reply.packet_size != reply.payload_size) {
      return {};
    }
    std::string payload(reply.payload_size, '\0');
    uint32_t trailer;
    if (!receive(payload.data(), payload.size()) ||
        !receive(&trailer, sizeof(trailer))) return {};
    const auto response = json::parse(payload, nullptr, false);
    if (!response.is_array() || response.size() != 1 || !response[0].is_object() ||
        response[0].value("path", "") != path ||
        !response[0].contains("value")) return {};
    return response[0]["value"];
  }

  bool set(const std::string& root, const json& fields) {
    auto patch = json::array();
    for (const auto& [key, value] : fields.items()) {
      patch.push_back({{"op", "replace"}, {"path", root + key}, {"value", value}});
    }
    return send_request(0, patch);
  }

 private:
  bool send_request(int command, const json& request) {
    if (!connected_) return false;
    const auto payload = request.dump();
    PacketHeader header;
    header.command = command;
    header.payload_size = header.packet_size = payload.size();
    std::string packet(reinterpret_cast<const char*>(&header), sizeof(header));
    packet += payload;
    packet.append(sizeof(uint32_t), '\0');  // RKAIQ protocol trailer.
    for (size_t offset = 0; offset < packet.size();) {
      const auto sent = send(fd_, packet.data() + offset, packet.size() - offset,
                             MSG_NOSIGNAL);
      if (sent < 0 && errno == EINTR) continue;
      if (sent <= 0) return false;
      offset += sent;
    }
    return true;
  }

  bool receive(void* buffer, size_t size) {
    auto* bytes = static_cast<char*>(buffer);
    while (size) {
      const auto count = recv(fd_, bytes, size, 0);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) return false;
      bytes += count;
      size -= count;
    }
    return true;
  }

  int fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  bool connected_ = false;
};

int value_of(const std::map<std::string, int>& settings, size_t index) {
  const auto& control = controls[index];
  const auto found = settings.find(control.id);
  return found == settings.end() ? control.default_value
                                : std::clamp(found->second, control.minimum, control.maximum);
}

json iq_profile(const char* profile_path) {
  std::ifstream file(profile_path);
  return json::parse(file, nullptr, false).at("main_scene").at(0)
      .at("sub_scene").at(0).at("scene_isp21");
}

bool apply_exposure(IspConnection& isp, const json& profile,
                    const std::map<std::string, int>& settings) {
  const auto before = isp.get(exposure);
  auto weights = profile.at("ae_calib").at("CommCtrl").at("AecGridWeight");
  const int mode = value_of(settings, 0);
  const int preset = value_of(settings, 1);
  const bool cap = !mode && preset != 0;
  const std::string target = mode ? "RK_AIQ_OP_MODE_MANUAL" : "RK_AIQ_OP_MODE_AUTO";
  json changes = {{"/AecOpType", target},
                  {"/stAdvanced/SetAeRangeEn", static_cast<int>(cap)}};
  if (mode) {
    changes["/stManual/LinearAE/TimeValue"] = value_of(settings, 2) / 1000000.0;
    changes["/stManual/LinearAE/GainValue"] = value_of(settings, 3) / 100.0;
  }
  if (cap) {
    auto range = before.at("stAuto").at("LinAeRange");
    range["stExpTimeRange"]["Max"] = preset == 1 ? 0.002 : 0.004;
    changes["/stAdvanced/SetLinAeRange"] = range;
    if (preset == 2) {
      // RKAIQ's linear exposure grid is 15 by 15 in sensor coordinates.
      for (size_t i = 0; i < weights.size(); ++i) {
        weights[i] = weights[i].get<int>() * (i / 15 >= 8 ? 4 : 1);
      }
    }
  }
  changes["/GridWeights/uCoeff"] = weights;
  if (!isp.set(exposure, changes)) return false;
  const auto after = isp.get(exposure);
  if (after.at("AecOpType") != target ||
      after.at("stAdvanced").at("SetAeRangeEn") != static_cast<int>(cap) ||
      after.at("GridWeights").at("uCoeff") != weights) return false;
  if (cap) {
    const double max_seconds = after.at("stAdvanced").at("SetLinAeRange")
        .at("stExpTimeRange").at("Max").get<double>();
    return std::abs(max_seconds - (preset == 1 ? 0.002 : 0.004)) < 0.000001;
  }
  if (!mode) return true;
  const auto& manual = after.at("stManual").at("LinearAE");
  return std::abs(manual.at("TimeValue").get<double>() -
                  value_of(settings, 2) / 1000000.0) < 0.000001 &&
         std::abs(manual.at("GainValue").get<double>() -
                  value_of(settings, 3) / 100.0) < 0.001;
}

json manual_wb_gains(const json& profile, int kelvin, bool direct_imx462) {
  const auto& lights = profile.at("wb_v21").at("autoPara").at("lightSources");
  // Interpolate the calibration's reference illuminants in reciprocal Kelvin.
  static constexpr std::array<std::pair<int, const char*>, 5> anchors{{
      {2300, "HZ"}, {2856, "A"}, {5000, "D50"}, {6500, "D65"}, {7500, "D75"}}};
  const auto gains_for = [&lights](const char* name) {
    const auto found = std::find_if(lights.begin(), lights.end(), [name](const json& light) {
      return light.at("name") == name;
    });
    return found == lights.end() ? json{} : found->at("standardGainValue");
  };
  const auto upper = std::upper_bound(anchors.begin() + 1, anchors.end() - 1, kelvin,
      [](int value, const auto& anchor) { return value < anchor.first; });
  const auto lower = upper - 1;
  const double blend = (1.0 / kelvin - 1.0 / lower->first) /
                       (1.0 / upper->first - 1.0 / lower->first);
  const auto low = gains_for(lower->second);
  const auto high = gains_for(upper->second);
  // Correct the donor module's manual gains for the direct IMX462.
  static constexpr std::array<double, 4> correction{0.48, 1.07, 1.07, 1.35};
  auto gains = json::array();
  for (size_t channel = 0; channel < correction.size(); ++channel) {
    const double first = low.at(channel).get<double>();
    const double last = high.at(channel).get<double>();
    const double scale = direct_imx462 ? correction[channel] : 1.0;
    gains.push_back(std::clamp((first + (last - first) * blend) * scale,
                               0.5, 8.0));
  }
  return gains;
}

bool apply_white_balance(IspConnection& isp, const json& profile,
                         const std::map<std::string, int>& settings,
                         bool direct_imx462) {
  const bool automatic = value_of(settings, 4) != 0;
  const int kelvin = value_of(settings, 5);
  const std::string mode = automatic ? "CALIB_WB_MODE_AUTO" : "CALIB_WB_MODE_MANUAL";
  json changes = {{"/control/mode", mode}};
  json gains;
  if (!automatic) {
    gains = manual_wb_gains(profile, kelvin, direct_imx462);
    changes["/manualPara/mode"] = "CALIB_MWB_MODE_WBGAIN";
    changes["/manualPara/cfg/mwbGain"] = gains;
  }
  // Changing the calibration's WB mode keeps it active when gamma reloads IQ.
  if (!isp.set("/wb_v21", changes) ||
      isp.get("/wb_v21/control/mode") != mode ||
      isp.get(std::string(wb_mode) + "/mode") != (automatic ? "OP_AUTO" : "OP_MANUAL")) {
    return false;
  }
  if (automatic) return true;
  const auto applied = isp.get("/wb_v21/manualPara/cfg/mwbGain");
  if (!applied.is_array() || applied.size() != gains.size()) return false;
  for (size_t channel = 0; channel < gains.size(); ++channel) {
    if (std::abs(applied[channel].get<double>() - gains[channel].get<double>()) > 0.001)
      return false;
  }
  return true;
}

bool apply_gamma(IspConnection& isp, const json& profile, int value) {
  auto curve = profile.at("agamma_calib_v10").at("GammaTuningPara").at("Gamma_curve");
  if (value != 0) {
    for (auto& point : curve) {
      point = std::lround(4095 * std::pow(point.get<double>() / 4095, 100.0 / value));
    }
  }
  return isp.set(gamma_curve, {{"", curve}}) && isp.get(gamma_curve) == curve;
}
}  // namespace

bool available(const char* profile_path) {
  std::ifstream profile(profile_path);
  return profile.good() && IspConnection{}.connected();
}

bool apply(const char* profile_path, const std::map<std::string, int>& settings,
           const std::string& changed) {
  if (settings.empty()) return true;
  try {
    IspConnection isp;
    if (!isp.connected()) return false;
    const auto profile = iq_profile(profile_path);
    const bool gamma = changed == "ISP_GAMMA" ||
                       (changed.empty() && settings.count("ISP_GAMMA"));
    if (gamma && !apply_gamma(isp, profile, value_of(settings, 6))) return false;
    const bool wb = changed == "ISP_WB_AUTO" || changed == "ISP_WB_K" ||
                    (changed.empty() && settings.count("ISP_WB_AUTO"));
    if (wb && !apply_white_balance(isp, profile, settings,
                                  std::string_view(profile_path) == imx462_profile)) {
      return false;
    }
    // Gamma and white balance updates can reload calibration. Reapply AE last.
    if (changed.empty() || gamma || wb || changed == "ISP_AE_MODE" ||
        changed == "ISP_AE_PROFILE" || changed == "ISP_EXPOSURE_US" || changed == "ISP_GAIN") {
      if (!apply_exposure(isp, profile, settings)) return false;
    }
    return true;
  } catch (const json::exception&) {
    return false;
  }
}
}  // namespace zero3w_isp
