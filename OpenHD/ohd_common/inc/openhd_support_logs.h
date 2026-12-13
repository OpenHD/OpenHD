#pragma once

#include <string>

namespace openhd::log {
// A bounded bundle of recent system and application diagnostics for MAVLink.
std::string collect_support_logs();
}
