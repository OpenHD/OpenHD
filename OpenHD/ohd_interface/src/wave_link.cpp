#include "wave_link.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include "wave_rx_stats.h"
#include "wave_video_mtu.h"
#ifdef OPENHD_WAVE_BENCH_WAKE
thread_local uint64_t wave_bench_poll_ns = 0;
#endif
namespace {
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ &&
              __atomic_always_lock_free(4, nullptr));
void require(bool ok) {
  if (!ok) throw std::runtime_error("Wave IPC unavailable or incompatible");
}
template <class T>
T get(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}
template <class T>
void put(uint8_t* p, T v) {
  memcpy(p, &v, sizeof v);
}
uint64_t clock_ns() {
  timespec t{};
  require(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
  return t.tv_sec * 1000000000ULL + t.tv_nsec;
}
unsigned option(const char* name, unsigned fallback) {
  const char* text = std::getenv(name);
  if (!text) return fallback;
  unsigned value = 0;
  auto end = text + strlen(text);
  auto parsed = std::from_chars(text, end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    throw std::invalid_argument(name);
  return value;
}
// STATS/2 contains six records (delivered, expired, congested, superseded).
// Count both video streams only. Keep application rejections separate.
void read_video_stats(int socket, uint64_t generation, uint32_t rejected) {
  char label[7]{};
  alignas(cmsghdr) uint8_t rights[CMSG_SPACE(sizeof(int))]{};
  iovec iov{label, sizeof label};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = rights;
  msg.msg_controllen = sizeof rights;
  const auto n = recvmsg(socket, &msg, MSG_CMSG_CLOEXEC);
  auto c = CMSG_FIRSTHDR(&msg);
  require(n >= 0 && c && c->cmsg_level == SOL_SOCKET &&
          c->cmsg_type == SCM_RIGHTS);
  uint8_t data[216]{};
  bool valid = false;
  for (size_t pos = 0; CMSG_LEN(pos + sizeof(int)) <= c->cmsg_len;
       pos += sizeof(int)) {
    const auto fd = get<int>(CMSG_DATA(c) + pos);
    constexpr int expected =
        F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL;
    const auto seals = fcntl(fd, F_GET_SEALS);
    struct stat st {};
    if (c->cmsg_len == CMSG_LEN(sizeof(int)) && seals >= 0 &&
        (seals & expected) == expected && !fstat(fd, &st) &&
        st.st_size == static_cast<off_t>(sizeof data))
      valid = pread(fd, data, sizeof data, 0) == sizeof data;
    close(fd);
  }
  require(valid && n == 7 && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) &&
          !memcmp(label, "STATS/2", 7) && !memcmp(data, "WSTAT/2", 8) &&
          get<uint64_t>(data + 8) == generation);
  auto sum = [&](size_t offset) {
    return get<uint32_t>(data + 56 + offset) +
           get<uint32_t>(data + 120 + offset);
  };
  openhd::wave_rx::publish_local(rejected, sum(8), sum(16));
}
}  // namespace
WaveLink::WaveLink(const std::string& name, bool is_air) : air(is_air) {
  try {
    if (option("OPENHD_WAVE_HANDOFF", 0) == 1)
      handoff = std::make_unique<std::array<wave::Handoff, 6>>();
    const char* role = std::getenv("WAVE_ROLE");
    passive = !air && role && !std::strcmp(role, "passive");
    const wave::Radio manual = {option("OPENHD_WAVE_MCS", 5),
                                option("OPENHD_WAVE_BW", 40),
                                option("OPENHD_WAVE_FEC", 0)};
    controls = std::make_shared<wave::Controls>(manual);
    requested = manual.request();
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    require(!name.empty() && name.size() < sizeof addr.sun_path);
    memcpy(addr.sun_path + 1, name.data(), name.size());
    control = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    require(control >= 0 &&
            connect(control, reinterpret_cast<sockaddr*>(&addr),
                    offsetof(sockaddr_un, sun_path) + 1 + name.size()) == 0);
    timeval tv{2, 0};
    require(setsockopt(control, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
    ucred cred{};
    socklen_t n = sizeof cred;
    require(getsockopt(control, SOL_SOCKET, SO_PEERCRED, &cred, &n) == 0 &&
            cred.uid == geteuid());
    require(send(control, "WAVE/2", 6, MSG_NOSIGNAL) == 6);
    uint8_t meta[30]{};
    alignas(cmsghdr) uint8_t rights[CMSG_SPACE(sizeof fd)]{};
    iovec iov{meta, sizeof meta};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = rights;
    msg.msg_controllen = sizeof rights;
    auto received = recvmsg(control, &msg, MSG_CMSG_CLOEXEC);
    auto c = CMSG_FIRSTHDR(&msg);
    require(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len == CMSG_LEN(sizeof fd));
    memcpy(fd, CMSG_DATA(c), sizeof fd);
    require(received == 30 && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) &&
            !memcmp(meta, "WAVE/2", 6) &&
            get<uint32_t>(meta + 14) == stride * 12 &&
            get<uint32_t>(meta + 18) == 64 &&
            get<uint32_t>(meta + 22) == 1536 && get<uint32_t>(meta + 26) == 40);
    generation = get<uint64_t>(meta + 6);
    struct stat st {};
    constexpr int seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    int mask = fcntl(fd[0], F_GET_SEALS);
    require(mask >= 0 && (mask & seals) == seals && fstat(fd[0], &st) == 0 &&
            st.st_size == static_cast<off_t>(stride * 12));
    for (int i : {1, 2}) {
      int flags = fcntl(fd[i], F_GETFL);
      require(flags >= 0 && (flags & O_NONBLOCK));
    }
    auto ptr = mmap(nullptr, stride * 12, PROT_READ | PROT_WRITE, MAP_SHARED,
                    fd[0], 0);
    require(ptr != MAP_FAILED);
    map = static_cast<uint8_t*>(ptr);
    uint8_t start[13]{'S', 'T', 'A', 'R', 'T'};
    put(start + 5, generation);
    require(send(control, start, 13, MSG_NOSIGNAL) == 13);
    auto deadline = clock_ns() + 16000000000ULL;
    for (;;) {
      require(send(control, "CAPS/2", 6, MSG_NOSIGNAL) == 6);
      uint8_t caps[28]{};
      require(recv(control, caps, 28, MSG_TRUNC) == 28 &&
              !memcmp(caps, "WCAPS/2", 8) &&
              get<uint64_t>(caps + 8) == generation && caps[17] == 6);
      for (int i = 0; i < 6; i++) require(caps[18 + i] == i + 1);
      // A listener can boot long before Air. Wave has already validated
      // its local credential and will publish only authenticated RX data.
      if (caps[16] == 3 || (passive && caps[16] == 2)) {
        if (caps[16] == 3) media_generation.store(generation);
        capacity = get<uint32_t>(caps + 24);
        require(capacity > 0 && capacity <= 1496);
        break;
      }
      require(caps[16] == 2 && clock_ns() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (air) {
      uint8_t query[8] = {'L', 'I', 'N',           'K',
                          '/', '2', manual.code(), uint8_t(manual.parity)};
      require(send(control, query, 8, MSG_NOSIGNAL) == 8);
      read_reports(media_generation.load());
    }
    if (air) {
      require(capacity >= 564);
      openhd::wave_mtu::limit.store(capacity);
    }
    active = true;
    worker = std::thread(&WaveLink::run, this);
  } catch (...) {
    cleanup();
    throw;
  }
}
// Do not wake the supervisor for packets, remote silence or passive join.
// Only a local IPC failure invalidates the shared rings.
bool WaveLink::wait_for_disconnect(std::chrono::milliseconds timeout) const {
  std::unique_lock<std::mutex> guard(disconnect_mutex);
  return disconnected.wait_for(guard, timeout, [this] { return !session_active(); });
}

void WaveLink::mark_disconnected() {
  {
    std::lock_guard<std::mutex> guard(disconnect_mutex);
    active = false;
  }
  disconnected.notify_all();
}

void WaveLink::cleanup() {
  mark_disconnected();
  if (control >= 0) shutdown(control, SHUT_RDWR);
  if (controller.joinable()) controller.join();
  if (worker.joinable()) worker.join();
  if (map) munmap(map, stride * 12);
  for (auto f : fd)
    if (f >= 0) close(f);
  if (control >= 0) close(control);
}
WaveLink::~WaveLink() {
  cleanup();
  if (handoff)
    for (unsigned i = 0; i < handoff->size(); ++i) (*handoff)[i].report(i);
  if (!air) {
    for (unsigned i = 0; i < order.size(); ++i) {
      const auto& s = order[i].stats;
      if (s.received)
        std::fprintf(stderr,
                     "Wave RX cam=%u received=%u emitted=%u late=%u expired=%u "
                     "skipped=%u duplicate=%u buffered=%u timeout=%u "
                     "boundary=%u overflow=%u markers=%u\n",
                     i, s.received, s.emitted, s.late, s.expired, s.skipped,
                     s.duplicate, s.buffered, s.timed_out, s.boundary,
                     s.overflow, rx_markers[i]);
    }
  }
  if (air) {
    std::fprintf(stderr,
                 "Wave pictures primary=%u incomplete=%u secondary=%u "
                 "incomplete_secondary=%u\n",
                 tx_pictures[0], tx_incomplete[0], tx_pictures[1],
                 tx_incomplete[1]);
    std::fprintf(stderr,
                 "Wave TX rejected=%u full_primary=%llu full_secondary=%llu "
                 "smart_idr_fragments=%llu\n",
                 rejected.load(),
                 static_cast<unsigned long long>(video_full[0]),
                 static_cast<unsigned long long>(video_full[1]),
                 static_cast<unsigned long long>(video_idr[0] + video_idr[1]));
  }
}
uint32_t* WaveLink::counter(unsigned r, bool tail) {
  return reinterpret_cast<uint32_t*>(map + r * stride + (tail ? 64 : 0));
}
uint8_t* WaveLink::slot(unsigned r, uint32_t idx) {
  return map + r * stride + 128 + (idx % 64) * 1536;
}
bool WaveLink::submit(unsigned s, const std::vector<uint8_t>& data,
                      uint8_t priority) {
  std::lock_guard<std::mutex> guard(locks[s]);
  unsigned r = 2 * s;
  uint32_t h = __atomic_load_n(counter(r, false), __ATOMIC_RELAXED);
  if (passive || !active || data.empty() || data.size() > capacity ||
      sequences[s] > UINT32_MAX) {
    ++rejected;
    return false;
  }
  auto full = [&] {
    return h - __atomic_load_n(counter(r, true), __ATOMIC_ACQUIRE) >= 64;
  };
  auto now = clock_ns();
  // One absolute deadline across all fragments, including incremental
  // RTP callbacks. Only this camera's producer lock is held. Do not extend
  // the packet TTL or wait for a new frame when a marker is lost.
  bool blocked = full();
  if (s == 1 || s == 3) {
    auto& until = burst_until[s / 2];
    if (blocked) {
      // A large IDR may span multiple worker callbacks. Only spend the
      // extra time when the local ring is actually full, once per picture.
      if (!until) until = now + ((priority & 3) == 2 ? 4000000ULL : 2000000ULL);
      while (active && clock_ns() < until) {
        if (!(blocked = full())) break;
        std::this_thread::yield();
      }
    }
    const auto cam = s / 2;
    tx_damaged[cam] |= blocked;
    if (priority & 4) {
      ++tx_pictures[cam];
      tx_incomplete[cam] += tx_damaged[cam];
      tx_damaged[cam] = false;
      until = 0;
    }
    if (blocked) ++video_full[s / 2];
  }
  if (!active || blocked) {
    ++rejected;
    return false;
  }
  auto b = slot(r, h);
  put(b, static_cast<uint32_t>(data.size()));
  put(b + 4, static_cast<uint32_t>(sequences[s]++));
  put(b + 8, now);
  put(b + 16, now + (s == 0 ? 10000000ULL
                            : (s == 1 || s == 3 ? 16667000ULL : 100000000ULL)));
  // Bit 2 closes parity at the picture boundary even in manual mode.
  b[24] = priority & ((requested.load() & 0x8000) ? 7 : 4);
  if ((s == 1 || s == 3) && (b[24] & 3) == 2) ++video_idr[s / 2];
  memcpy(b + 40, data.data(), data.size());
  __atomic_store_n(counter(r, false), h + 1, __ATOMIC_RELEASE);
  if (eventfd_write(fd[1], 1) != 0) {
    mark_disconnected();
    return false;
  }
  return true;
}
void WaveLink::transmit_telemetry_data(TelemetryTxPacket p) {
  bool rc = p.packet_type == TelemetryPacketType::RC;
  if (p.data && (!rc || !air)) submit(rc ? 0 : 2, *p.data);
}
void WaveLink::transmit_video_data(int camera,
                                   const openhd::FragmentedVideoFrame& f) {
  if (!air || (camera != 0 && camera != 1)) return;
  auto id = camera ? 3u : 1u;
  const uint8_t priority = f.is_idr_frame ? 2 : (f.is_intra_stream ? 1 : 0);
  if (f.dirty_frame) {
    submit(id, *f.dirty_frame, priority | 4);
    return;
  }
  for (size_t i = 0; i < f.rtp_fragments.size(); ++i) {
    const auto& d = f.rtp_fragments[i];
    if (!d) continue;
    const bool end =
        f.is_subframe_batch
            ? d->size() >= 12 && ((*d)[0] >> 6) == 2 && ((*d)[1] & 0x80)
            : i + 1 == f.rtp_fragments.size();
    submit(id, *d, priority | (end ? 4 : 0));
  }
}
void WaveLink::transmit_audio_data(const openhd::AudioPacket& p) {
  if (air && p.data) submit(4, *p.data);
}
bool WaveLink::transmit_update(const std::vector<uint8_t>& data) {
  return submit(5, data);
}
void WaveLink::on_update(std::function<void(const uint8_t*, size_t)> cb) {
  std::lock_guard<std::mutex> lock(update_lock);
  update = std::move(cb);
}
void WaveLink::emit_video(unsigned cam, const uint8_t* payload, unsigned size) {
  rx_markers[cam] += size >= 12 && (payload[1] & 128);
  const auto start = handoff ? clock_ns() : 0;
  on_receive_video_data(cam, payload, size);
  if (handoff) {
    // Buffered packets can differ from the slot that triggered the flush.
    const auto rtp = size >= 12 ? (payload[2] << 8) | payload[3] : 0;
    (*handoff)[1 + 2 * cam].emitted(start, clock_ns(), rtp);
  }
}
void WaveLink::drain(unsigned s) {
  unsigned r = 2 * s + 1;
  auto t = __atomic_load_n(counter(r, true), __ATOMIC_RELAXED);
  // Wave publishes the first usable index with each authenticated peer
  // change. Never mix queued commands or a partial RTP burst across epochs.
  auto* mark = reinterpret_cast<const uint64_t*>(map + r * stride + 8);
  const auto current = __atomic_load_n(mark, __ATOMIC_ACQUIRE);
  auto h = __atomic_load_n(counter(r, false), __ATOMIC_ACQUIRE);
  require(h - t <= 64);
  if (current != remote_marks[s]) {
    const auto cutoff = static_cast<uint32_t>(current);
    require(cutoff - t <= h - t);
    t = cutoff;
    __atomic_store_n(counter(r, true), t, __ATOMIC_RELEASE);
    remote_marks[s] = current;
    if (handoff) (*handoff)[s].reset_epoch();
    if (s == 1 || s == 3) order[s / 2].reset_session();
    if (s == 0) {
      for (auto& r : refresh) r.store(0);
      {
        std::lock_guard<std::mutex> guard(report_lock);
        reports = {};
        media_generation.fetch_add(1);
      }
    }
  }
  if (s == 0 && h != t) t = h - 1;
  while (t != h && active) {
    if (__atomic_load_n(mark, __ATOMIC_ACQUIRE) != current) break;
    auto b = slot(r, t);
    auto len = get<uint32_t>(b);
    require(len > 0 && len <= capacity);
    auto data = b + 40;
    const auto now = clock_ns();
    const auto deadline = get<uint64_t>(b + 16);
    const auto seq = get<uint32_t>(b + 4);
    if (handoff)
      (*handoff)[s].read(get<uint64_t>(b + 8), now, deadline, seq, h - t);
    if (now >= deadline) {
      ++rejected;
    } else if (s == 1 || s == 3) {
      const auto cam = s / 2;
      order[cam].push(seq, data, len, now, deadline,
                      [&](const uint8_t* payload, unsigned size) {
                        emit_video(cam, payload, size);
                      });
    } else {
      const auto start = handoff ? clock_ns() : 0;
      if (s == 0 || s == 2) {
        on_receive_telemetry_data(
            std::make_shared<std::vector<uint8_t>>(data, data + len));
      } else if (s == 4) {
        on_receive_audio_data(data, len);
      } else {
        std::function<void(const uint8_t*, size_t)> cb;
        {
          std::lock_guard<std::mutex> lock(update_lock);
          cb = update;
        }
        if (cb) cb(data, len);
      }
      if (handoff) (*handoff)[s].emitted(start, clock_ns(), seq);
    }
    __atomic_store_n(counter(r, true), ++t, __ATOMIC_RELEASE);
  }
}
std::array<wave::Measurement, 2> WaveLink::measurements() const {
  std::lock_guard<std::mutex> guard(report_lock);
  return active ? reports : std::array<wave::Measurement, 2>{};
}
void WaveLink::read_reports(uint64_t query_peer) {
  uint8_t bytes[80];
  require(recv(control, bytes, sizeof bytes, MSG_TRUNC) == sizeof bytes &&
          !memcmp(bytes, "WLINK/2", 8) &&
          get<uint64_t>(bytes + 8) == generation);
  // A reply already in flight at peer replacement belongs to the old
  // report sequence. Consume the socket packet without publishing it.
  if (query_peer != media_generation.load()) return;
  const bool radio = bytes[78] == 1;
  if (radio)
    require(bytes[76] >= 1 && bytes[76] <= 12 && (bytes[77] & 127) <= 2);
  const auto at = get<uint64_t>(bytes + 16);
  require(at <= clock_ns() / 1000);
  std::array<wave::Measurement, 2> next{};
  for (unsigned i = 0; i < next.size(); ++i) {
    auto b = bytes + 24 + i * 24;
    auto age = get<uint32_t>(b + 20);
    require(age <= at && get<uint32_t>(b + 16) <= get<uint32_t>(b + 12));
    next[i] = {get<uint32_t>(b),
               get<uint32_t>(b + 4),
               get<uint32_t>(b + 8),
               get<uint32_t>(b + 12),
               get<uint32_t>(b + 16),
               at - age,
               get<int8_t>(bytes + 72 + 2 * i),
               get<int8_t>(bytes + 73 + 2 * i)};
  }
  {
    std::lock_guard<std::mutex> guard(report_lock);
    reports = next;
    controls->applied = radio ? get<uint16_t>(bytes + 76) : 0;
    has_radio = radio;
  }
  if (radio && (requested.load() & 0x8000)) {
    for (unsigned i = 0; i < next.size(); ++i)
      if (bytes[79] & (1u << i)) refresh[i] = at * 1000 + 500000000;
  }
  if (has_radio) {
    // Report the applied profile, never a pending controller request.
    openhd::wave_rx::Snapshot tx{'W',
                                 'V',
                                 'T',
                                 '1',
                                 bytes[76],
                                 uint8_t(bytes[77] & 127),
                                 uint8_t(bytes[77] >> 7),
                                 0};
    const auto drops = rejected.load();
    for (unsigned i = 0; i < 4; ++i) tx[8 + i] = uint8_t(drops >> (8 * i));
    openhd::wave_rx::publish(tx);
  }
}
// Single call by the owner after route registration. Encoder callbacks
// may block and must never run on the media/RC worker.
void WaveLink::start_smartlink(uint32_t minimum, uint32_t maximum,
                               std::function<void(uint32_t)> recommend,
                               std::function<bool()> enabled) {
  require(air && !controller.joinable() && recommend && enabled);
  auto tolerance = option("OPENHD_WAVE_LOSS_BP", 100);
  wave::SmartLink initial(1, minimum,
                          wave::SmartLink::startup(minimum, maximum), maximum,
                          tolerance);
  controls->configure(minimum, maximum, tolerance);
  controller = std::thread([this, initial, tolerance, minimum, maximum,
                            enabled = std::move(enabled),
                            recommend = std::move(recommend)]() mutable {
    auto manual = controls->manual();
    wave::PeerFeedback peer(media_generation.load(), initial, manual, tolerance);
    auto& loops = peer.loops;
    auto& adaptive = peer.adaptive;
    auto& radio_budget = peer.radio_budget;
    auto& activity = peer.activity;
    wave::PictureBudget picture_budget;
    std::array<uint64_t, 2> sequence{}, full{}, idr{};
    wave::LocalBudget local;
    uint32_t previous = wave::SmartLink::startup(minimum, maximum);
    bool previously_active = false;
    while (active) {
      const auto profile = controls->manual();
      const auto cap = controls->get(wave::Controls::CAP);
      const auto loss = controls->get(wave::Controls::LOSS);
      if (profile.mcs != manual.mcs || loss != tolerance)
        adaptive.tune(profile, loss);
      manual = profile;
      if (cap != maximum || loss != tolerance) {
        maximum = cap;
        tolerance = loss;
        previous = std::min(previous, maximum);
        initial = wave::SmartLink(1, minimum,
                                  wave::SmartLink::startup(minimum, maximum),
                                  maximum, tolerance);
        for (auto& loop : loops) loop.tune(maximum, tolerance);
      }
      if (!enabled()) {
        // The OpenHD allocation callback restores saved encoder rates once
        // when automatic allocation is turned off.
        if (previously_active) {
          requested = manual.request();
          try {
            recommend(previous);
          } catch (...) {
            ++rejected;
            return;
          }
          previously_active = false;
        }
        requested = manual.request();
        for (auto& pending : refresh) pending = 0;
        peer = wave::PeerFeedback(media_generation.load(), initial, manual,
                                  tolerance);
        local = {};
        picture_budget = {};
        for (unsigned i = 0; i < 2; ++i) {
          std::lock_guard<std::mutex> guard(locks[1 + 2 * i]);
          sequence[i] = sequences[1 + 2 * i];
          full[i] = video_full[i];
          idr[i] = video_idr[i];
        }
        previous = wave::SmartLink::startup(minimum, maximum);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        continue;
      }
      previously_active = true;
      // Never pair a LINK/2 acknowledgement with a different snapshot.
      std::array<wave::Measurement, 2> r;
      bool radio;
      uint16_t applied;
      uint64_t epoch;
      {
        std::lock_guard<std::mutex> guard(report_lock);
        if (!active) break;
        r = reports;
        radio = has_radio.load();
        applied = controls->applied.load();
        epoch = media_generation.load();
      }
      if (peer.synchronize(epoch, initial, manual, tolerance)) {
        previous = std::min(previous, wave::SmartLink::startup(minimum, maximum));
        for (auto& loop : loops) loop.limit_rate(previous);
      }
      const auto target = adaptive.current();
      auto now = clock_ns() / 1000;
      bool sample = false;
      uint32_t rate = maximum;
      uint64_t accepted = 0, dropped = 0, important = 0;
      for (unsigned i = 0; i < 2; ++i) {
        unsigned stream = 1 + 2 * i;
        uint64_t submitted;
        {
          std::lock_guard<std::mutex> guard(locks[stream]);
          submitted = sequences[stream];
          accepted += submitted - sequence[i];
          important += video_idr[i] - idr[i];
          idr[i] = video_idr[i];
          dropped += video_full[i] - full[i];
          full[i] = video_full[i];
        }
        bool sending = submitted != sequence[i];
        sequence[i] = submitted;
        // A report for the previous MCS cannot renew the current
        // profile's loss timer or raise its encoder budget.
        if (radio) {
          if (!wave::RadioBudget::matches(r[i], target, applied)) r[i] = {};
          radio_budget.observe(r[i], target, applied, now);
        }
        bool valid = r[i].fresh(now) && r[i].expected;
        bool outage = activity[i].outage(now, sending, r[i]);
        if (radio) {
          if (i == 0) adaptive.update(r[i], now, outage);
          if (valid) loops[i].confirm(r[i].profile);
        }
        if (!valid && !outage && !r[i].fresh(now)) continue;
        auto current =
            loops[i].update(outage ? wave::Measurement{} : r[i], now);
        if (valid || outage) {
          rate = std::min(rate, current);
          sample = true;
        }
      }
      if (sample) previous = rate;
      try {
        unsigned parity = 0;
        if (radio) {
          const auto next = adaptive.current();
          const auto ceiling = radio_budget.limit(next, applied);
          previous = std::min(previous, ceiling);
          for (auto& loop : loops) loop.limit_rate(ceiling);
          // Keep the larger parity reserve until Wave accepts the change.
          parity = std::max(next.parity, (applied >> 8) & 3u);
        }
        const auto offered = std::max(
            minimum,
            picture_budget.apply(previous, parity, accepted, important));
        // Publish the lower encoder budget before requesting a downshift.
        // On an upshift the old ceiling remains until the new report.
        recommend(local.apply(offered, minimum, accepted, dropped, now));
        if (radio) requested = adaptive.current().request() | 0x8000;
      } catch (...) {
        ++rejected;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });
}
void WaveLink::run() {
  try {
    bool pending = false, stats = false;
    const bool diagnostics =
        air && has_radio && option("OPENHD_WAVE_RUNTIME", 0) == 1;
    uint64_t query_peer = 0;
    uint64_t next_stats = 0;
    bool discover = !air && std::getenv("WAVE_ROLE");
    bool cards = false;
    uint64_t next = 0;
    while (active) {
      int timeout = -1;
      if ((air || discover || cards) && !pending) {
        auto now = clock_ns();
        if (now >= next) {
          auto cfg = requested.load();
          if (!(cfg & 0x8000)) cfg = controls->manual().request();
          uint8_t query[8] = {'L', 'I', 'N',          'K',
                              '/', '2', uint8_t(cfg), uint8_t(cfg >> 8)};
          stats = diagnostics && now >= next_stats;
          const int length = air && !stats ? 8 : 7;
          if (stats) memcpy(query, "STATS/2", 7);
          if (!air) memcpy(query, discover ? "CARDS/1" : "CARDS/2", 7);
          query_peer = media_generation.load();
          auto n = send(control, query, length, MSG_NOSIGNAL | MSG_DONTWAIT);
          if (n == length)
            pending = true;
          else
            require(n < 0 && errno == EAGAIN);
          if (stats && pending)
            next_stats = now + 1000000000;
          else
            next = now + (air ? 100000000 : 200000000);
        }
        if (!pending) timeout = int((next - now + 999999) / 1000000);
      }
      if (!air) {
        for (unsigned cam = 0; cam < order.size(); ++cam) {
          if (!order[cam].deadline()) continue;
          const unsigned stream = 1 + 2 * cam;
          const auto* mark = reinterpret_cast<const uint64_t*>(
              map + (stream * 2 + 1) * stride + 8);
          if (__atomic_load_n(mark, __ATOMIC_ACQUIRE) != remote_marks[stream]) {
            drain(stream);
            continue;
          }
          const auto now = clock_ns();
          order[cam].expire(now, [&](const uint8_t* payload, unsigned size) {
            emit_video(cam, payload, size);
          });
          if (auto due = order[cam].deadline()) {
            auto ms = int((due - now + 999999) / 1000000);
            if (timeout < 0 || ms < timeout) timeout = ms;
          }
        }
      }
      pollfd f[2]{{control, POLLIN, 0}, {fd[2], POLLIN, 0}};
      int rc = poll(f, 2, timeout);
#ifdef OPENHD_WAVE_BENCH_WAKE
      wave_bench_poll_ns = clock_ns();
#endif
      if (rc < 0 && errno == EINTR) continue;
      if (rc < 0 || (f[0].revents & ~POLLIN) || (f[1].revents & ~POLLIN)) break;
      if (f[0].revents & POLLIN) {
        require(pending);
        if (stats) {
          read_video_stats(control, generation, rejected.load());
        } else if (air) {
          read_reports(query_peer);
        } else {
          uint8_t bytes[528]{};
          auto size = recv(control, bytes, sizeof bytes, MSG_TRUNC);
          if (discover) {
            // Older radio daemons have zero padding instead of WVR1.
            cards = size == 528 && !memcmp(bytes, "WCARDS/1", 8) &&
                    get<uint64_t>(bytes + 8) == generation &&
                    !memcmp(bytes + 43, "WVR1", 4);
            discover = false;
          } else if (size == 72 && !memcmp(bytes, "WCARDS/2", 8) &&
                     get<uint64_t>(bytes + 8) == generation &&
                     !memcmp(bytes + 16, "WVR1", 4)) {
            openhd::wave_rx::Snapshot sample;
            memcpy(sample.data(), bytes + 16, sample.size());
            openhd::wave_rx::publish(sample);
          } else {
            cards = false;
          }
        }
        pending = false;
      }
      if (!(f[1].revents & POLLIN)) continue;
      eventfd_t n;
      require(eventfd_read(fd[2], &n) == 0);
      // The first RX event after a pending passive start is a verified
      // delivery or an authenticated generation change. Card stats alone
      // must never mark the session ready.
      if (passive && media_generation.load() == 0)
        media_generation.store(generation);
      for (unsigned s : {0, 2, 1, 4, 3, 5}) drain(s);
    }
  } catch (...) {
    ++rejected;
  }
  mark_disconnected();
}
