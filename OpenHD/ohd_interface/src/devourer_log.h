#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <string>

namespace openhd::log {

// Resolve one directory at a time without following symlinks. Bind every
// rotation operation to the resulting descriptor and fixed filenames.
class DevourerLogDirectory {
 public:
  DevourerLogDirectory() = default;
  DevourerLogDirectory(const DevourerLogDirectory&) = delete;
  DevourerLogDirectory& operator=(const DevourerLogDirectory&) = delete;
  ~DevourerLogDirectory() {
    if (fd >= 0) ::close(fd);
  }

  bool enter(const std::filesystem::path& directory) {
    if (fd < 0 || !directory.is_absolute()) return false;
    for (const auto& part : directory.relative_path()) {
      if (part.empty() || part == ".") continue;
      if (part == "..") return false;
      if (::mkdirat(fd, part.c_str(), 0755) != 0 && errno != EEXIST) return false;
      const int next = ::openat(fd, part.c_str(), flags);
      if (next < 0) return false;
      ::close(fd);
      fd = next;
    }
    return true;
  }

  bool rotate() const {
    constexpr std::array names{"devourer.log", "devourer.log.1",
                               "devourer.log.2", "devourer.log.3"};
    struct stat status {};
    if (::fstatat(fd, names.front(), &status, AT_SYMLINK_NOFOLLOW) != 0)
      return errno == ENOENT;
    if (!S_ISREG(status.st_mode) || status.st_nlink != 1) return false;
    if (status.st_size < 10 * 1024 * 1024) return true;
    for (auto i = names.size() - 1; i > 0; --i) {
      if (::renameat(fd, names[i - 1], fd, names[i]) != 0 && errno != ENOENT)
        return false;
    }
    return true;
  }

 private:
  static constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
  int fd = ::open("/", flags);
};

inline std::string prepare_devourer_log(const std::filesystem::path& directory) {
  DevourerLogDirectory log;
  if (!log.enter(directory) || !log.rotate()) return {};
  return (directory / "devourer.log").string();
}
}  // namespace openhd::log
