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

#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "openhd_image_release.h"
#include "openhd_settings_imp.h"

static void expect(std::string_view got, std::string_view want) {
  if (got != want) {
    throw std::runtime_error("expected [" + std::string(want) + "], got [" +
                             std::string(got) + "]");
  }
}

int main() {
  using openhd::image_release_from_text;
  expect(image_release_from_text("OpenHD-3.0.0-rc1\n"), "3.0.0-rc1");
  expect(image_release_from_text("  OpenHD-3.0.0-dev.1234\r\n"), "3.0.0-dev.1234");
  expect(image_release_from_text("3.0.0\nsecond line\n"), "3.0.0");
  expect(image_release_from_text("OpenHD-3.0.0"), "3.0.0");
  expect(image_release_from_text("Open"), "Open");  // shorter than the prefix
  expect(image_release_from_text(" \n"), "");
  expect(image_release_from_text(""), "");
  // Only plain release names are shown and logged
  expect(image_release_from_text("OpenHD-3.0.0 rc1\n"), "");
  expect(image_release_from_text("OpenHD-\x1b[2J3.0.0\n"), "");
  expect(image_release_from_text("OpenHD-\n"), "");
  expect(image_release_from_text("OpenHD-" + std::string(65, '1')), "");
  expect(image_release_from_text("3.0.0+local~1_a"), "3.0.0+local~1_a");

  // The setting offers the name whole or not at all
  expect(openhd::image_release_for_setting("3.0.0-dev.12345"), "3.0.0-dev.12345");
  expect(openhd::image_release_for_setting("3.0.0-dev.123456"), "");
  expect(openhd::image_release_row("3.0.0-rc1"), "Image: 3.0.0-rc1");
  expect(openhd::image_release_row(""), "");

  expect(openhd::get_image_release("/nonexistent/image-release"), "");
  const std::string file = "test_image_release.txt";
  std::ofstream(file) << "OpenHD-3.0.0-beta2\n";
  expect(openhd::get_image_release(file.c_str()), "3.0.0-beta2");

  // The IMAGE_RELEASE param: present for a release that fits, else left out
  std::vector<openhd::Setting> params;
  openhd::append_image_release_param(params, file.c_str());
  if (params.size() != 1 || params[0].id != "IMAGE_RELEASE") {
    throw std::runtime_error("expected the IMAGE_RELEASE param");
  }
  expect(std::get<openhd::StringSetting>(params[0].setting).value, "3.0.0-beta2");
  std::ofstream(file) << "OpenHD-3.0.0-dev.123456\n";
  openhd::append_image_release_param(params, file.c_str());
  openhd::append_image_release_param(params, "/nonexistent/image-release");
  if (params.size() != 1) throw std::runtime_error("expected no further param");

  // The whole first line counts, not the part before a NUL byte or a buffer end
  std::ofstream(file) << std::string("OpenHD-3.0.0\0-dev.1234\n", 23);
  expect(openhd::get_image_release(file.c_str()), "");
  std::ofstream(file) << "OpenHD-3.0.0" << std::string(115, ' ') << "-dev.1234\n";
  expect(openhd::get_image_release(file.c_str()), "");
  std::ofstream(file) << "OpenHD-3.0.0" << std::string(300, ' ') << "-dev.1234\n";
  expect(openhd::get_image_release(file.c_str()), "");
  std::ofstream(file) << std::string(120, ' ') << "OpenHD-3.0.0\n" << std::string(300, 'x');
  expect(openhd::get_image_release(file.c_str()), "3.0.0");

  std::ofstream(file) << "";
  expect(openhd::get_image_release(file.c_str()), "");
  std::remove(file.c_str());
  std::cout << "test_image_release passed\n";
  return 0;
}
