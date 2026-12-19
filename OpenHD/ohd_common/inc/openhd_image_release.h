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

#include <array>
#include <cstdio>
#include <string>
#include <string_view>

namespace openhd {

// Where the ImageBuilder writes the release of the image (3.0.0-beta1,
// 3.0.0-rc2, 3.0.0, 3.0.0-dev.1234), as "OpenHD-<release>".
static constexpr auto IMAGE_RELEASE_FILE = "/usr/share/openhd/image-release";

// Read-only string settings reach QOpenHD with at most 15 characters.
static constexpr std::size_t IMAGE_RELEASE_SETTING_MAX = 15;

// A release name as the ImageBuilder writes it: letters, digits and . _ + ~ -,
// at most 64 characters. Anything else in the file is not shown or logged.
inline bool is_valid_image_release(std::string_view release) noexcept {
  constexpr std::string_view allowed =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+~-";
  return !release.empty() && release.size() <= 64 &&
         release.find_first_not_of(allowed) == std::string_view::npos;
}

// The release named in the text of that file: its first line, without the
// "OpenHD-" prefix and surrounding blanks. Empty if it names no valid one.
inline std::string_view image_release_from_text(std::string_view text) noexcept {
  if (const auto end = text.find('\n'); end != std::string_view::npos) {
    text.remove_suffix(text.size() - end);
  }
  const auto first = text.find_first_not_of(" \t\r");
  if (first == std::string_view::npos) return {};
  text.remove_prefix(first);
  text.remove_suffix(text.size() - 1 - text.find_last_not_of(" \t\r"));
  if (constexpr std::string_view prefix = "OpenHD-";
      text.size() >= prefix.size() &&
      std::char_traits<char>::compare(text.data(), prefix.data(), prefix.size()) == 0) {
    text.remove_prefix(prefix.size());
  }
  return is_valid_image_release(text) ? text : std::string_view{};
}

// The release as the IMAGE_RELEASE setting offers it: whole or not at all, as
// a cut name could stand for another image.
inline std::string_view image_release_for_setting(std::string_view release) noexcept {
  return release.size() <= IMAGE_RELEASE_SETTING_MAX ? release : std::string_view{};
}

// The dashboard row for the release; empty without one.
inline std::string image_release_row(std::string_view release) {
  std::string row;
  if (!release.empty()) row.append("Image: ").append(release);
  return row;
}

// The release of the image OpenHD runs on; empty when it was not installed
// from a release image (a package update or a build of its own).
inline std::string get_image_release(const char* file = IMAGE_RELEASE_FILE) {
  std::array<char, 256> buffer{};
  std::FILE* in = std::fopen(file, "r");
  if (in == nullptr) return {};
  const std::size_t size = std::fread(buffer.data(), 1, buffer.size(), in);
  std::fclose(in);
  // Counted, so that a NUL byte makes the name invalid instead of ending it
  const std::string_view text(buffer.data(), size);
  // A first line that does not fit is no release name; its start could be one
  if (size == buffer.size() && text.find('\n') == std::string_view::npos) return {};
  return std::string(image_release_from_text(text));
}

}  // namespace openhd

#endif  // OPENHD_IMAGE_RELEASE_H
