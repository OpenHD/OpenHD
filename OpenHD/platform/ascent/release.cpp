// Convert the checked-out OpenHD C++ constants to a C header for the air unit.
#include <cstdint>
#include <iostream>
#include "openhd_global_constants.hpp"
#include "routing/MavlinkComponent.hpp"

int main() {
  using namespace openhd;
  std::cout << "#define AIR_ID " << OHD_SYS_ID_AIR
            << "\n#define GROUND_ID " << OHD_SYS_ID_GROUND
            << "\n#define OHD_RELEASE \"" << get_ohd_version_as_string()
            << "\"\n#define OHD_FIELDS " << +MAJOR_VERSION << "," << +MINOR_VERSION
            << "," << +PATCH_VERSION << "," << +RELEASE_TYPE << "," << +RC_VERSION
            << "\n";
}
