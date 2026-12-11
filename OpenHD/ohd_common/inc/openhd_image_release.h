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

namespace openhd {

// Where the ImageBuilder writes the release of the image (3.0.0-beta1,
// 3.0.0-rc2, 3.0.0, 3.0.0-dev.1234), as "OpenHD-<release>".
static constexpr auto IMAGE_RELEASE_FILE = "/usr/share/openhd/image-release";

// The release named in the text of that file: its first line, without the
// "OpenHD-" prefix and surrounding blanks. Empty if it names none.
inline std::string image_release_from_text(const std::string& text) {
  std::string line = text.substr(0, text.find('\n'));
  const auto first = line.find_first_not_of(" \t\r");
  if (first == std::string::npos) return "";
  line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
  static const std::string prefix = "OpenHD-";
  if (line.rfind(prefix, 0) == 0) line = line.substr(prefix.size());
  return line;
}

// The release of the image OpenHD runs on; empty when it was not installed
// from a release image (a package update or a build of its own).
inline std::string get_image_release(const std::string& file = IMAGE_RELEASE_FILE) {
  std::ifstream in(file);
  if (!in) return "";
  std::string line;
  std::getline(in, line);
  return image_release_from_text(line);
}

}  // namespace openhd

#endif  // OPENHD_IMAGE_RELEASE_H
