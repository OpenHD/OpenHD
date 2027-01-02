#include <cassert>
#include <string_view>
#include <iostream>

#include "openhd_plugin_manager.h"

int main(int argc, char* argv[]) {
  auto& manager = openhd::PluginManager::instance();
  const auto missing_loaded = manager.load_plugins(
      true, {"/definitely/not/a/real/openhd/plugin/directory"});
  assert(missing_loaded == 0);
  assert(manager.loaded_plugin_count() == 0);
  assert(!manager.is_plugin_loaded("siyi"));
  if (argc == 2 && std::string_view(argv[1]) == "--providers-only") {
    if (manager.load_plugins(true) != 0) return 1;
  } else if (argc == 2) {
    const auto plugin_loaded = manager.load_plugins(true, {argv[1]});
    assert(plugin_loaded == 1);
    assert(manager.loaded_plugin_count() == 1);
  }
  manager.shutdown();
  std::cout << "Plugin loader test passed\n";
  return 0;
}
