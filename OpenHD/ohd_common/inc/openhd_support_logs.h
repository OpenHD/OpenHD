#pragma once

#include <string>

namespace openhd::log {
// A bounded bundle of recent system and application diagnostics for MAVLink.
std::string collect_support_logs();
// The input paths and kernel messages are obtained locally by the firmware.
std::string format_usb_diagnostics(const std::string& sysfs, const std::string& kernel);
std::string collect_usb_diagnostics();
}
