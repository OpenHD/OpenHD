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

#ifndef OPENHD_IMAGE_RELEASE_H
#define OPENHD_IMAGE_RELEASE_H

#include <fstream>
#include <string>
#include <string_view>

namespace openhd {

// Where the ImageBuilder writes the release of the image (3.0.0-beta1,
// 3.0.0-rc2, 3.0.0, 3.0.0-dev.1234), as "OpenHD-<release>".
static constexpr auto IMAGE_RELEASE_FILE = "/usr/share/openhd/image-release";

// A release name as the ImageBuilder writes it: letters, digits and . _ + ~ -,
// at most 64 characters. Anything else in the file is not shown or logged.
inline bool is_valid_image_release(std::string_view release) {
  if (release.empty() || release.size() > 64) return false;
  for (const char c : release) {
    const bool letter_or_digit = (c >= 'a' && c <= 'z') ||
                                 (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    if (!letter_or_digit && c != '.' && c != '_' && c != '+' && c != '~' && c != '-') {
      return false;
    }
  }
  return true;
}

// The release named in the text of that file: its first line, without the
// "OpenHD-" prefix and surrounding blanks. Empty if it names no valid one.
inline std::string image_release_from_text(std::string_view text) {
  std::string_view line = text.substr(0, text.find('\n'));
  const auto first = line.find_first_not_of(" \t\r");
  if (first == std::string_view::npos) return "";
  line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
  if (constexpr std::string_view prefix = "OpenHD-"; line.substr(0, prefix.size()) == prefix) {
    line.remove_prefix(prefix.size());
  }
  return is_valid_image_release(line) ? std::string(line) : "";
}

// Read-only string settings reach QOpenHD with at most 15 characters.
static constexpr std::size_t IMAGE_RELEASE_SETTING_MAX = 15;

// The release as the IMAGE_RELEASE setting offers it: whole or not at all, as
// a cut name could stand for another image.
inline std::string image_release_for_setting(const std::string& release) {
  return release.size() <= IMAGE_RELEASE_SETTING_MAX ? release : "";
}

// The release of the image OpenHD runs on; empty when it was not installed
// from a release image (a package update or a build of its own).
inline std::string get_image_release(const char* file = IMAGE_RELEASE_FILE) {
  std::ifstream in(file);
  std::string line;
  if (!in || !std::getline(in, line)) return "";
  return image_release_from_text(line);
}

}  // namespace openhd

#endif  // OPENHD_IMAGE_RELEASE_H
