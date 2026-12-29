#pragma once
namespace openhd::thermal {
inline bool valid_palette(int palette) {
  return palette >= 0 && palette <= 10000000;
}
void apply_palette(int node, int palette);
}  // namespace openhd::thermal
