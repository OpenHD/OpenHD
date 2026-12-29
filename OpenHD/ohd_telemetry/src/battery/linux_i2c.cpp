#include "monitor.h"

#ifdef __linux__
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <string>
#endif

namespace openhd::battery {
#ifdef __linux__
namespace {
class LinuxRegisters final : public Registers {
 public:
  explicit LinuxRegisters(const Input& input) : address_(input.address) {
    const auto path = "/dev/i2c-" + std::to_string(input.bus);
    fd_ = open(path.c_str(), O_RDWR | O_CLOEXEC);
    // Check for a bound kernel driver. Never force ownership of its address.
    if (fd_ >= 0 && ioctl(fd_, I2C_SLAVE, address_) < 0) {
      close(fd_);
      fd_ = -1;
    }
  }
  LinuxRegisters(const LinuxRegisters&) = delete;
  LinuxRegisters& operator=(const LinuxRegisters&) = delete;
  ~LinuxRegisters() override {
    if (fd_ >= 0) close(fd_);
  }
  std::optional<uint16_t> read(uint8_t reg) override {
    if (fd_ < 0) return std::nullopt;
    uint8_t data[2]{};
    i2c_msg messages[] = {{address_, 0, 1, &reg},
                          {address_, I2C_M_RD, 2, data}};
    i2c_rdwr_ioctl_data transfer{messages, 2};
    if (ioctl(fd_, I2C_RDWR, &transfer) != 2) return std::nullopt;
    return static_cast<uint16_t>((data[0] << 8) | data[1]);
  }

 private:
  const uint16_t address_;
  int fd_;
};
}  // namespace
#endif

std::optional<Reading> read_linux(const Input& input) {
#ifdef __linux__
  LinuxRegisters regs(input);
  return measure(input, regs);
#else
  (void)input;
  return std::nullopt;
#endif
}
}  // namespace openhd::battery
