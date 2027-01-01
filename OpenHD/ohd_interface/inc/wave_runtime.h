#pragma once
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "wave_channel.h"
#include "wave_link.h"
#include "wave_settings.h"
#include "wave_rx_stats.h"

namespace wave {
// RDC1 lives on a separate local socket. USB calls and storage never run
// inside the IPC receive callback or under a video ring lock.
class Runtime {
  struct Inbox {
    std::mutex lock;
    Channel::Packet latest;
  };
  std::shared_ptr<Inbox> inbox_ = std::make_shared<Inbox>();
  std::shared_ptr<Store> store_;
  Channel::Role role_;
  int socket_ = -1;
  std::mutex command_;
  int base_, side_, maximum_;
  std::string list_;
  std::atomic<int> current_, desired_, power_;
  std::mutex request_;
  std::atomic<bool> stop_{false};
  std::atomic<const char*> failure_{nullptr};
  bool pending_ = false;
  void fail(const char* reason) {
    const char* expected = nullptr;
    if (failure_.compare_exchange_strong(expected, reason))
      shutdown(socket_, SHUT_RDWR);
  }
  std::thread thread_;
  bool allowed(int ch) const {
    return ch == base_ ||
           (ch > 0 && ch <= 196 && (ch <= 14) == (base_ <= 14) &&
            list_.find("," + std::to_string(ch) + ",") != std::string::npos);
  }
  bool command(int op, int value) {
    std::lock_guard<std::mutex> guard(command_);
    uint8_t msg[] = {'R', 'D', 'C', '1', uint8_t(op), uint8_t(value)};
    uint8_t reply[7]{};
    if (send(socket_, msg, sizeof msg, MSG_NOSIGNAL) != sizeof msg ||
        recv(socket_, reply, sizeof reply, MSG_TRUNC) != sizeof reply ||
        memcmp(reply, "RDC1", 4) || reply[4] > 1 || !reply[5]) {
      fail("Devourer control connection lost or invalid reply");
      return false;
    }
    current_ = reply[5];
    power_ = reply[6];
    return reply[4] && (!op || value == reply[4 + op]);
  }
  // Report cumulative counters on change, outside the video/RC callbacks.
  // USB and driver failures can overlap. Never add them together.
  std::array<unsigned, 7> last_errors_{};
  void report_errors(const openhd::wave_rx::Diagnostics& d, unsigned rejected) {
    auto field = [&](size_t at) {
      unsigned value = 0;
      for (unsigned j = 0; j < 4; ++j)
        value |= unsigned(d[at + j]) << (8 * j);
      return value;
    };
    const std::array<unsigned, 7> errors{rejected, field(16), field(20),
                                         field(24), field(28), field(32),
                                         field(36)};
    if (errors == last_errors_) return;
    last_errors_ = errors;
    std::fprintf(stderr,
                 "Wave local counters rejected=%u busy=%u expired=%u "
                 "driver=%u other=%u rxDrops=%u usbFailed=%u\n",
                 errors[0], errors[1], errors[2], errors[3], errors[4],
                 errors[5], errors[6]);
  }
  bool sample_radio(unsigned rejected) {
    std::lock_guard<std::mutex> guard(command_);
    constexpr uint8_t query[] = {'R', 'D', 'C', '1', 3, 0};
    openhd::wave_rx::Diagnostics d{};
    if (send(socket_, query, sizeof query, MSG_NOSIGNAL) == sizeof query) {
      auto n = recv(socket_, d.data(), d.size(), MSG_TRUNC);
      // Older daemons reject this opcode. Leave channel controls usable.
      if (n == 7 && !memcmp(d.data(), "RDC1", 4) && !d[4]) return false;
      if (n == sizeof d && d[6] == (role_ == Channel::Passive) &&
          openhd::wave_rx::publish_diagnostics(d)) {
        report_errors(d, rejected);
        if (!(d[10] & 1)) fail("Devourer primary RX worker stopped");
        return true;
      }
    }
    fail("Devourer diagnostics disconnected or invalid");
    return false;
  }
  bool change_power(int n) {
    if (role_ == Channel::Passive || n < 0 || n > maximum_) return false;
    int previous = power_;
    if (!command(2, n)) return false;
    if (store_->save("WAVE_PWR_IDX", n)) return true;
    command(2, previous);
    return false;
  }
  void run(WaveLink& link) {
    Channel state(
        role_, base_, side_, [this](int n) { return allowed(n); },
        [this](int n) { return command(1, n); },
        [&link](const auto& packet) { link.transmit_update(packet); });
    bool diagnostics = true;
    auto next = std::chrono::steady_clock::now();
    while (!stop_ && link.session_active() && !failure()) {
      if (std::chrono::steady_clock::now() >= next) {
        if (diagnostics)
          diagnostics = sample_radio(link.drops());
        else if (!command(0, 0))
          fail("Devourer status query failed");
        if (failure()) return;
        next = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      }
      if (list_ == ",,") {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        continue;
      }
      auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                     .count();
      Channel::Packet packet;
      {
        std::lock_guard<std::mutex> guard(inbox_->lock);
        packet.swap(inbox_->latest);
      }
      if (!packet.empty()) state.receive(packet, now);
      if (role_ == Channel::Ground) {
        std::lock_guard<std::mutex> guard(request_);
        if (state.ready() && pending_)
          state.request(desired_, uint32_t(now) | 1, now);
        int before = state.current();
        state.tick(now);
        if (state.ready() && (pending_ || before != state.current())) {
          desired_ = state.current();
          if (!store_->save("WAVE_CHANNEL", state.current()))
            std::fprintf(stderr, "Wave channel could not be saved\n");
          pending_ = false;
        }
      } else {
        state.tick(now);
        desired_ = state.current();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  }

 public:
  Runtime(Channel::Role role, int base, int side, int maximum,
          const std::string& list, std::shared_ptr<Store> store)
      : store_(std::move(store)),
        role_(role),
        base_(base),
        side_(side),
        maximum_(maximum),
        list_("," + list + ","),
        current_(base),
        desired_(base),
        power_(maximum) {}
  const char* failure() const { return failure_.load(); }
  bool start(std::shared_ptr<WaveLink> link) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    constexpr char name[] = "openhd-devourer.ctl";
    memcpy(addr.sun_path + 1, name, sizeof(name) - 1);
    socket_ = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    timeval timeout{1, 0};
    ucred cred{};
    socklen_t len = sizeof cred;
    if (socket_ < 0 ||
        setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                   sizeof timeout) ||
        setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                   sizeof timeout) ||
        connect(socket_, reinterpret_cast<sockaddr*>(&addr),
                offsetof(sockaddr_un, sun_path) + sizeof(name)) ||
        getsockopt(socket_, SOL_SOCKET, SO_PEERCRED, &cred, &len) ||
        cred.uid != geteuid() || !command(0, 0) || current_ != base_ ||
        power_ != maximum_)
      return false;
    int power = store_->read("WAVE_PWR_IDX");
    if (role_ != Channel::Passive && power >= 0 && power <= maximum_)
      command(2, power);
    if (list_ != ",,") {
      int saved = store_->read("WAVE_CHANNEL");
      if (role_ == Channel::Ground && allowed(saved) && saved != base_) {
        desired_ = saved;
        pending_ = true;
      }
      link->on_update([box = inbox_](const uint8_t* p, size_t n) {
        if (!Channel::control(p, n)) return;
        std::lock_guard<std::mutex> guard(box->lock);
        box->latest.assign(p, p + n);
      });
    }
    thread_ = std::thread([this, link] {
      try {
        run(*link);
      } catch (...) {
        fail("Devourer channel control failed");
      }
    });
    return true;
  }
  ~Runtime() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    if (socket_ >= 0) close(socket_);
  }
  void append(std::vector<openhd::Setting>& out, std::weak_ptr<Runtime> self) {
    bool writable = role_ == Channel::Ground && list_ != ",,";
    out.push_back({"WAVE_CHANNEL",
                   openhd::IntSetting{desired_,
                                      [self, writable](std::string, int n) {
                                        auto r = self.lock();
                                        if (!r || !writable || !r->allowed(n))
                                          return false;
                                        std::lock_guard<std::mutex> guard(
                                            r->request_);
                                        if (r->pending_)
                                          return n == r->desired_;
                                        r->pending_ = true;
                                        r->desired_ = n;
                                        return true;
                                      },
                                      [self] {
                                        auto r = self.lock();
                                        return r ? r->desired_.load() : 0;
                                      }},
                   nullptr, !writable});
    out.push_back(
        {"WAVE_CUR_CH",
         openhd::IntSetting{current_, [](std::string, int) { return false; },
                            [self] {
                              auto r = self.lock();
                              return r ? r->current_.load() : 0;
                            }},
         nullptr, true});
    out.push_back(
        {"WAVE_PWR_IDX",
         openhd::IntSetting{power_,
                            [self](std::string, int n) {
                              auto r = self.lock();
                              return r && r->change_power(n);
                            },
                            [self] {
                              auto r = self.lock();
                              return r ? r->power_.load() : 0;
                            }},
         [max = maximum_] { return nlohmann::json{{"maximum", max}}; },
         role_ == Channel::Passive});
  }
};

inline const char* session_failure(const WaveLink* link, const Runtime* runtime) {
  if (runtime) {
    if (auto reason = runtime->failure()) return reason;
  }
  return link && !link->session_active() ? "Wave IPC disconnected" : nullptr;
}
}  // namespace wave
