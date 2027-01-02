/******************************************************************************
 * OpenHD runtime plugin loader.
 ******************************************************************************/

#include "openhd_plugin_manager.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <sstream>
#include <utility>

#include "openhd_spdlog.h"
#include "openhd_spdlog_include.h"

namespace {

constexpr const char* kDefaultPluginPath = "/usr/local/lib/openhd/plugins";

void host_log(int32_t level, const char* plugin_name, const char* message) {
  const auto logger = openhd::log::create_or_get("plugins");
  const std::string name = plugin_name ? plugin_name : "unknown";
  const std::string text = message ? message : "";
  switch (level) {
    case OPENHD_PLUGIN_LOG_DEBUG:
      logger->debug("[{}] {}", name, text);
      break;
    case OPENHD_PLUGIN_LOG_INFO:
      logger->info("[{}] {}", name, text);
      break;
    case OPENHD_PLUGIN_LOG_WARN:
      logger->warn("[{}] {}", name, text);
      break;
    default:
      logger->error("[{}] {}", name, text);
      break;
  }
}

std::vector<std::string> default_search_paths() {
  const char* configured = std::getenv("OPENHD_PLUGIN_PATH");
  if (!configured || configured[0] == '\0') return {kDefaultPluginPath};

  std::vector<std::string> result;
  std::stringstream stream(configured);
  std::string path;
  while (std::getline(stream, path, ':')) {
    if (!path.empty()) result.push_back(path);
  }
  return result.empty() ? std::vector<std::string>{kDefaultPluginPath}
                        : result;
}

}  // namespace

namespace openhd {

struct PluginManager::LoadedPlugin {
  std::filesystem::path path;
  void* library = nullptr;
  const openhd_plugin_descriptor* descriptor = nullptr;
};

PluginManager& PluginManager::instance() {
  static PluginManager manager;
  return manager;
}

PluginManager::PluginManager() = default;

PluginManager::~PluginManager() {
  // Do not use OpenHD logging from a static destructor: the logger registry may
  // already have been destroyed. main() normally calls shutdown explicitly.
  for (auto it = m_plugins.rbegin(); it != m_plugins.rend(); ++it) {
    const auto& plugin = *it;
    try {
      if (plugin->descriptor->shutdown) plugin->descriptor->shutdown();
    } catch (...) {
    }
    dlclose(plugin->library);
  }
  m_plugins.clear();
}

std::size_t PluginManager::load_plugins(bool is_air) {
  return load_plugins(is_air, default_search_paths());
}

std::size_t PluginManager::load_plugins(
    bool is_air, const std::vector<std::string>& search_paths) {
  const auto logger = openhd::log::create_or_get("plugins");
  const uint32_t role = is_air ? OPENHD_PLUGIN_ROLE_AIR
                               : OPENHD_PLUGIN_ROLE_GROUND;
  const openhd_plugin_host host{sizeof(openhd_plugin_host),
                                OPENHD_PLUGIN_ABI_VERSION, host_log};
  const openhd_plugin_context context{sizeof(openhd_plugin_context), role};

  std::vector<std::filesystem::path> candidates;
  for (const auto& search_path : search_paths) {
    std::error_code ec;
    if (!std::filesystem::is_directory(search_path, ec)) {
      logger->debug("Plugin directory not present: {}", search_path);
      continue;
    }
    for (const auto& entry :
         std::filesystem::directory_iterator(search_path, ec)) {
      if (ec) {
        logger->warn("Cannot scan plugin directory {}: {}", search_path,
                     ec.message());
        break;
      }
      if (entry.is_regular_file(ec) && entry.path().extension() == ".so") {
        candidates.push_back(entry.path());
      }
    }
  }
  std::sort(candidates.begin(), candidates.end());

  const auto* wave_provider = std::getenv("WAVE_PROVIDER");
  for (const auto& path : candidates) {
    // Wave owns both the installed group provider and a configured
    // replacement. Never run their library constructors in OpenHD.
    std::error_code ec;
    if (path.filename() == "libopenhd_wave_group.so" ||
        (wave_provider && *wave_provider &&
         std::filesystem::equivalent(path, wave_provider, ec))) {
      logger->debug("Leaving provider {} for Wave", path.string());
      continue;
    }
    void* library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) {
      logger->error("Cannot load plugin {}: {}", path.string(), dlerror());
      continue;
    }

    dlerror();
    auto get_descriptor = reinterpret_cast<openhd_plugin_get_descriptor_fn>(
        dlsym(library, OPENHD_PLUGIN_ENTRYPOINT));
    const char* symbol_error = dlerror();
    if (symbol_error || !get_descriptor) {
      // A subsequent dlsym can invalidate the previous dlerror pointer.
      const std::string reason = symbol_error ? symbol_error : "unknown error";
      // Crypto providers share the plugin directory but have a dedicated ABI
      // and are consumed directly by Wave's packet hot path.
      dlerror();
      if (dlsym(library, "openhd_crypto_get_provider") != nullptr ||
          dlsym(library, "openhd_wave_provider") != nullptr) {
        logger->debug("Leaving crypto provider {} for Wave",
                      path.string());
        dlclose(library);
        continue;
      }
      logger->error("Ignoring plugin {}: missing {} ({})", path.string(),
                    OPENHD_PLUGIN_ENTRYPOINT,
                    reason);
      dlclose(library);
      continue;
    }

    const openhd_plugin_descriptor* descriptor = nullptr;
    try {
      descriptor = get_descriptor();
    } catch (...) {
      logger->error("Ignoring plugin {}: descriptor function threw",
                    path.string());
      dlclose(library);
      continue;
    }
    if (!descriptor ||
        descriptor->struct_size <
            offsetof(openhd_plugin_descriptor, on_video_settings_changed) ||
        descriptor->abi_version != OPENHD_PLUGIN_ABI_VERSION ||
        !descriptor->name) {
      logger->error("Ignoring incompatible plugin {}", path.string());
      dlclose(library);
      continue;
    }
    if ((descriptor->supported_roles & role) == 0U) {
      logger->debug("Skipping plugin {} on this unit role", descriptor->name);
      dlclose(library);
      continue;
    }

    int32_t init_result = 0;
    try {
      if (descriptor->init) init_result = descriptor->init(&host, &context);
    } catch (const std::exception& ex) {
      logger->error("Plugin {} initialization threw: {}", descriptor->name,
                    ex.what());
      init_result = -1;
    } catch (...) {
      logger->error("Plugin {} initialization threw", descriptor->name);
      init_result = -1;
    }
    if (init_result != 0) {
      logger->error("Plugin {} initialization failed ({})", descriptor->name,
                    init_result);
      dlclose(library);
      continue;
    }

    auto plugin = std::make_unique<LoadedPlugin>();
    plugin->path = path;
    plugin->library = library;
    plugin->descriptor = descriptor;
    logger->info("Loaded plugin {} v{} from {}", descriptor->name,
                 descriptor->version ? descriptor->version : "unknown",
                 path.string());
    m_plugins.push_back(std::move(plugin));
  }
  return m_plugins.size();
}

void PluginManager::notify_video_bitrate_changed(
    const openhd_plugin_video_bitrate_event& event) noexcept {
  const auto logger = openhd::log::create_or_get("plugins");
  for (const auto& plugin : m_plugins) {
    if (!plugin->descriptor->on_video_bitrate_changed) continue;
    try {
      plugin->descriptor->on_video_bitrate_changed(&event);
    } catch (const std::exception& ex) {
      logger->error("Plugin {} bitrate callback threw: {}",
                    plugin->descriptor->name, ex.what());
    } catch (...) {
      logger->error("Plugin {} bitrate callback threw",
                    plugin->descriptor->name);
    }
  }
}

void PluginManager::notify_video_settings_changed(
    const openhd_plugin_video_settings_event& event) noexcept {
  const auto logger = openhd::log::create_or_get("plugins");
  for (const auto& plugin : m_plugins) {
    const auto* descriptor = plugin->descriptor;
    const bool has_settings_callback =
        descriptor->struct_size >= sizeof(openhd_plugin_descriptor) &&
        descriptor->on_video_settings_changed != nullptr;
    try {
      if (has_settings_callback) {
        descriptor->on_video_settings_changed(&event);
      } else if (descriptor->on_video_bitrate_changed) {
        const openhd_plugin_video_bitrate_event legacy_event{
            sizeof(openhd_plugin_video_bitrate_event), event.camera_index,
            event.camera_type, event.bitrate_kbits, event.codec, event.width,
            event.height, event.ip_address};
        descriptor->on_video_bitrate_changed(&legacy_event);
      }
    } catch (const std::exception& ex) {
      logger->error("Plugin {} video settings callback threw: {}",
                    descriptor->name, ex.what());
    } catch (...) {
      logger->error("Plugin {} video settings callback threw",
                    descriptor->name);
    }
  }
}

bool PluginManager::notify_camera_control(
    const openhd_plugin_camera_control_event& event) noexcept {
  const auto logger = openhd::log::create_or_get("plugins");
  bool accepted = false;
  for (const auto& plugin : m_plugins) {
    const auto* descriptor = plugin->descriptor;
    const bool has_control_callback =
        descriptor->struct_size >= sizeof(openhd_plugin_descriptor) &&
        descriptor->on_camera_control != nullptr;
    if (!has_control_callback) continue;
    try {
      accepted = descriptor->on_camera_control(&event) == 0 || accepted;
    } catch (const std::exception& ex) {
      logger->error("Plugin {} camera-control callback threw: {}",
                    descriptor->name, ex.what());
    } catch (...) {
      logger->error("Plugin {} camera-control callback threw",
                    descriptor->name);
    }
  }
  return accepted;
}

void PluginManager::shutdown() noexcept {
  if (m_plugins.empty()) return;
  const auto logger = openhd::log::create_or_get("plugins");
  for (auto it = m_plugins.rbegin(); it != m_plugins.rend(); ++it) {
    const auto& plugin = *it;
    try {
      if (plugin->descriptor->shutdown) plugin->descriptor->shutdown();
    } catch (...) {
      logger->error("Plugin {} shutdown callback threw",
                    plugin->descriptor->name);
    }
    dlclose(plugin->library);
  }
  m_plugins.clear();
}

std::size_t PluginManager::loaded_plugin_count() const noexcept {
  return m_plugins.size();
}

bool PluginManager::is_plugin_loaded(std::string_view name) const noexcept {
  return std::any_of(m_plugins.begin(), m_plugins.end(),
                     [name](const auto& plugin) {
                       return plugin->descriptor->name != nullptr &&
                              name == plugin->descriptor->name;
                     });
}

}  // namespace openhd
