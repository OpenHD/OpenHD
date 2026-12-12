/******************************************************************************
 * OpenHD
 *
 * Licensed under the GNU General Public License (GPL) Version 3.
 *
 * This software is provided "as-is," without warranty of any kind, express or
 * implied, including but not limited to the warranties of merchantability,
 * fitness for a particular purpose, and non-infringement. For details, see the
 * full license in the LICENSE file provided with this source code.
 *
 * Non-Military Use Only:
 * This software and its associated components are explicitly intended for
 * civilian and non-military purposes. Use in any military or defense
 * applications is strictly prohibited unless explicitly and individually
 * licensed otherwise by the OpenHD Team.
 *
 * Contributors:
 * A full list of contributors can be found at the OpenHD GitHub repository:
 * https://github.com/OpenHD
 *
 * © OpenHD, All Rights Reserved.
 ******************************************************************************/

#include <iostream>
#include <stdexcept>

#include "openhd_global_constants.hpp"
#include "openhd_util.h"

static void test_execute_commands() {
  // We do echo 1, but the method should return "0" which stands for
  // command succesfully executed
  auto res = OHDUtil::run_command("echo", {"1"});
  std::cout << "Res is:" << res << "\n";
  if (res != 0) {
    throw std::runtime_error("run_command return does not match expected\n");
  }
  // Here we get the actual output in the shell, which should be 1
  auto res2 = OHDUtil::run_command_out("echo 1");
  std::cout << "Res2 is:[" << res2.value() << "]\n";
  if (res2 != "1\n") {
    throw std::runtime_error(
        "run_command_out return does not match expected\n");
  }
  auto res3 = OHDUtil::run_command_out("rambazambathiscommanddoesnotexist");
  if (res3 != std::nullopt) {
    std::cerr << "res3 is:[" << res3.value() << "]\n";
    // throw std::runtime_error("run_command_out an unknown command should
    // return command not found\n");
  }
}

int main() {
  test_execute_commands();
  using openhd::ohd_version_as_string;
  if (ohd_version_as_string(3, 0, 0, 4, 1) != "3.0.0-evo-rc1" ||
      ohd_version_as_string(3, 0, 0, 4) != "3.0.0-evo-rc" ||
      openhd::get_ohd_version_as_string().find(
          ohd_version_as_string(openhd::MAJOR_VERSION, openhd::MINOR_VERSION,
                                openhd::PATCH_VERSION, openhd::RELEASE_TYPE)) != 0) {
    throw std::runtime_error("Release candidate version formatting failed");
  }
}
