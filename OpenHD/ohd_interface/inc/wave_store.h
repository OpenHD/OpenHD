#pragma once
#include <fcntl.h>
#include <unistd.h>

#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>

namespace wave {
// One file per role. Only explicit overrides are saved. The service profile
// remains the authority for limits and the rendezvous channel.
class Store {
 public:
  explicit Store(std::string path) : path_(std::move(path)) {
    std::ifstream in(path_);
    if (!in) return;
    auto values = nlohmann::json::parse(in, nullptr, false);
    if (values.is_object()) values_ = std::move(values);
  }
  int read(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = values_.find(id);
    if (it == values_.end() || !it->is_number_integer() || *it < 0 ||
        *it > 30000)
      return -1;
    return it->get<int>();
  }
  bool save(const std::string& id, int value) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (values_.contains(id) && values_.at(id) == value) return true;
    auto next = values_;
    next[id] = value;
    auto data = next.dump(2) + "\n";
    auto tmp = path_ + ".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return false;
    bool ok = write(fd, data.data(), data.size()) == ssize_t(data.size()) &&
              fsync(fd) == 0;
    if (close(fd) || !ok || rename(tmp.c_str(), path_.c_str())) {
      unlink(tmp.c_str());
      return false;
    }
    values_ = std::move(next);
    return true;
  }

 private:
  std::mutex mutex_;
  std::string path_;
  nlohmann::json values_ = nlohmann::json::object();
};
}  // namespace wave
