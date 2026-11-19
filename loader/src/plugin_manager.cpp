#include "plugin_manager.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <map>
#include <system_error>

#include "hooks.h"
#include "log.h"
#include "overlay.h"
#include "text.h"

namespace sml {

namespace {

constexpr std::string_view kPluginsSection = "Plugins";
constexpr std::string_view kLoadOrderSection = "LoadOrder";

// --- Guarded calls into plugin code ---------------------------------------
// A fault inside a plugin entry point is caught, reported and the plugin is
// disabled instead of taking the game down with it. These functions hold no
// objects with destructors, as required for __try.

struct Fault {
    DWORD code = 0;
};

bool guarded_load_library(const wchar_t* path, HMODULE* out, Fault* fault) {
    __try {
        *out = LoadLibraryExW(path, nullptr,
                              LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        return true;
    } __except (fault->code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guarded_free_library(HMODULE module, Fault* fault) {
    __try {
        FreeLibrary(module);
        return true;
    } __except (fault->code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guarded_info(SmlPluginInfoFn fn, const SmlPluginInfo** out, Fault* fault) {
    __try {
        *out = fn();
        return true;
    } __except (fault->code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guarded_load(SmlPluginLoadFn fn, const SmlHost* host, bool* result, Fault* fault) {
    __try {
        *result = fn(host);
        return true;
    } __except (fault->code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guarded_event(SmlPluginEventFn fn, SmlEvent event, Fault* fault) {
    __try {
        fn(event);
        return true;
    } __except (fault->code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::string describe_fault(const Fault& fault) {
    return std::format("crashed with exception 0x{:08X}", fault.code);
}

std::string event_name(SmlEvent event) {
    switch (event) {
    case SML_EVENT_GAME_READY: return "game-ready";
    case SML_EVENT_SHUTDOWN: return "shutdown";
    }
    return std::format("event {}", static_cast<int>(event));
}

std::string safe_string(const char* text) {
    return text != nullptr ? std::string(text) : std::string();
}

bool is_dll(const std::filesystem::path& path) {
    return iequals(to_utf8(path.extension().native()), ".dll");
}

} // namespace

std::string_view state_name(PluginState state) noexcept {
    switch (state) {
    case PluginState::Disabled: return "disabled";
    case PluginState::Rejected: return "rejected";
    case PluginState::Loaded: return "loaded";
    case PluginState::Failed: return "failed";
    }
    return "unknown";
}

std::vector<PluginCandidate> discover_plugins(const std::filesystem::path& mods_dir) {
    std::vector<PluginCandidate> found;
    std::error_code ec;
    std::filesystem::directory_iterator it(mods_dir, ec);
    if (ec) {
        return found;
    }

    auto add = [&](std::string name, std::filesystem::path path, bool folder_form) {
        auto existing = std::find_if(found.begin(), found.end(), [&](const PluginCandidate& c) {
            return iequals(c.name, name);
        });
        if (existing == found.end()) {
            found.push_back({std::move(name), std::move(path)});
        } else if (folder_form) {
            log::warn("Plugin '{}' exists as a folder and as a single DLL; using {}", name,
                      to_utf8(path.native()));
            existing->path = std::move(path);
        }
    };

    for (const auto& entry : it) {
        const std::filesystem::path& path = entry.path();
        if (entry.is_regular_file(ec) && is_dll(path)) {
            add(to_utf8(path.stem().native()), path, false);
        } else if (entry.is_directory(ec)) {
            std::filesystem::path inner = path / path.filename();
            inner += L".dll";
            if (std::filesystem::is_regular_file(inner, ec)) {
                add(to_utf8(path.filename().native()), inner, true);
            }
        }
    }

    std::sort(found.begin(), found.end(), [](const PluginCandidate& a, const PluginCandidate& b) {
        return iless(a.name, b.name);
    });
    return found;
}

std::vector<PluginCandidate> apply_load_order(std::vector<PluginCandidate> candidates,
                                              const Ini& settings) {
    std::multimap<long long, std::string> ordered_names;
    if (const Ini::Section* section = settings.find_section(kLoadOrderSection)) {
        for (const Ini::Entry& entry : section->entries) {
            long long position = 0;
            const char* end = entry.key.data() + entry.key.size();
            const auto [ptr, err] = std::from_chars(entry.key.data(), end, position);
            if (err != std::errc{} || ptr != end) {
                log::warn("Ignoring [LoadOrder] entry '{}': key must be a number", entry.key);
                continue;
            }
            ordered_names.emplace(position, entry.value);
        }
    }

    std::vector<PluginCandidate> result;
    result.reserve(candidates.size());
    for (const auto& [position, name] : ordered_names) {
        auto it = std::find_if(candidates.begin(), candidates.end(),
                               [&](const PluginCandidate& c) { return iequals(c.name, name); });
        if (it == candidates.end()) {
            log::warn("[LoadOrder] lists '{}', but no such plugin was found", name);
            continue;
        }
        result.push_back(std::move(*it));
        candidates.erase(it);
    }
    // Remaining candidates are already in alphabetical order.
    for (auto& candidate : candidates) {
        result.push_back(std::move(candidate));
    }
    return result;
}

PluginManager::PluginManager(std::filesystem::path mods_dir) : mods_dir_(std::move(mods_dir)) {}

// Plugin DLLs stay loaded: the process is exiting or the hooks they placed
// may still be referenced by other threads.
PluginManager::~PluginManager() = default;

bool PluginManager::load_all(Ini& settings) {
    bool settings_changed = false;
    auto candidates = apply_load_order(discover_plugins(mods_dir_), settings);
    log::info("Found {} plugin(s) in {}", candidates.size(), to_utf8(mods_dir_.native()));

    hooks::Owner next_owner = 1;
    for (auto& candidate : candidates) {
        auto plugin = std::make_unique<Plugin>();
        plugin->name = std::move(candidate.name);
        plugin->path = std::move(candidate.path);
        plugin->services.owner = next_owner++;
        plugin->services.name = plugin->name;
        plugin->services.data_dir = mods_dir_ / to_wide(plugin->name);

        if (!settings.get(kPluginsSection, plugin->name)) {
            settings.set(kPluginsSection, plugin->name, "true");
            settings_changed = true;
        }
        if (settings.get_bool(kPluginsSection, plugin->name, true)) {
            load_one(*plugin);
        } else {
            plugin->state = PluginState::Disabled;
            plugin->reason = "disabled in loader.ini";
            log::info("Skipping '{}': {}", plugin->name, plugin->reason);
        }
        plugins_.push_back(std::move(plugin));
    }

    log::info("{} of {} plugin(s) loaded", loaded_count(), plugins_.size());
    return settings_changed;
}

void PluginManager::load_one(Plugin& plugin) {
    const std::string path_text = to_utf8(plugin.path.native());
    log::debug("Loading '{}' from {}", plugin.name, path_text);

    Fault fault;
    HMODULE module = nullptr;
    if (!guarded_load_library(plugin.path.c_str(), &module, &fault)) {
        fail(plugin, "DllMain " + describe_fault(fault));
        return;
    }
    if (module == nullptr) {
        const DWORD error = GetLastError();
        reject(plugin, std::format("LoadLibrary failed with error {}", error), false);
        return;
    }
    plugin.module = module;

    auto info_fn = reinterpret_cast<SmlPluginInfoFn>(GetProcAddress(module, "sml_plugin_info"));
    auto load_fn = reinterpret_cast<SmlPluginLoadFn>(GetProcAddress(module, "sml_plugin_load"));
    plugin.on_event = reinterpret_cast<SmlPluginEventFn>(GetProcAddress(module, "sml_plugin_event"));
    // Up to sml_plugin_load only DllMain and sml_plugin_info have run, so a
    // plugin rejected here is unloaded again.
    if (info_fn == nullptr || load_fn == nullptr) {
        reject(plugin, "does not export sml_plugin_info and sml_plugin_load", true);
        return;
    }

    const SmlPluginInfo* info = nullptr;
    if (!guarded_info(info_fn, &info, &fault)) {
        fail(plugin, "sml_plugin_info " + describe_fault(fault));
        return;
    }
    if (info == nullptr) {
        reject(plugin, "sml_plugin_info returned null", true);
        return;
    }
    if (info->api_version == 0 || info->api_version > SML_API_VERSION) {
        reject(plugin,
               std::format("requires plugin API version {}, loader provides {}", info->api_version,
                           SML_API_VERSION),
               true);
        return;
    }
    plugin.info = info;

    plugin.context = make_plugin_context(plugin.services);
    bool accepted = false;
    if (!guarded_load(load_fn, &plugin.context->host, &accepted, &fault)) {
        fail(plugin, "sml_plugin_load " + describe_fault(fault));
        return;
    }
    if (!accepted) {
        // By contract the plugin has released everything it started; the
        // loader removes its hooks and unloads it only if that succeeded.
        reject(plugin, "sml_plugin_load returned false", remove_hooks(plugin));
        return;
    }

    plugin.state = PluginState::Loaded;
    log::info("Loaded '{}' {} by {} (API {})", safe_string(info->name), safe_string(info->version),
              info->author != nullptr ? info->author : "unknown author", info->api_version);
}

void PluginManager::reject(Plugin& plugin, std::string reason, bool unload_plugin) {
    plugin.state = PluginState::Rejected;
    plugin.reason = std::move(reason);
    log::error("Rejected '{}': {}", plugin.name, plugin.reason);
    if (unload_plugin) {
        unload(plugin);
    }
}

// A crashed plugin stays loaded: its threads or callbacks registered
// elsewhere may still run its code. Only its hooks are taken out.
void PluginManager::fail(Plugin& plugin, std::string reason) {
    plugin.state = PluginState::Failed;
    plugin.reason = std::move(reason);
    log::error("Disabled '{}': {}", plugin.name, plugin.reason);
    overlay::remove_owner(plugin.services.owner);
    remove_hooks(plugin);
    log::global().flush();
}

bool PluginManager::fail_owner(hooks::Owner owner, unsigned long exception_code) {
    for (auto& plugin : plugins_) {
        if (plugin->services.owner == owner && plugin->state == PluginState::Loaded) {
            fail(*plugin, std::format("overlay callback crashed with exception 0x{:08X}",
                                      exception_code));
            return true;
        }
    }
    return false;
}

bool PluginManager::remove_hooks(Plugin& plugin) {
    const hooks::RemoveResult result = hooks::remove_all(plugin.services.owner);
    if (result.removed != 0) {
        log::info("Removed {} hook(s) of '{}'", result.removed, plugin.name);
    }
    if (result.failed != 0) {
        log::error("{} hook(s) of '{}' could not be removed and stay active; the plugin stays "
                   "loaded",
                   result.failed, plugin.name);
        return false;
    }
    return true;
}

void PluginManager::unload(Plugin& plugin) {
    overlay::remove_owner(plugin.services.owner);
    if (plugin.module == nullptr) {
        return;
    }
    Fault fault;
    if (!guarded_free_library(plugin.module, &fault)) {
        log::error("Unloading '{}' {}", plugin.name, describe_fault(fault));
    }
    plugin.module = nullptr;
    plugin.info = nullptr;
    plugin.on_event = nullptr;
}

void PluginManager::dispatch(SmlEvent event) {
    const std::string name = event_name(event);
    for (auto& plugin : plugins_) {
        if (plugin->state != PluginState::Loaded || plugin->on_event == nullptr) {
            continue;
        }
        log::debug("Sending {} to '{}'", name, plugin->name);
        dispatching_.store(plugin.get());
        Fault fault;
        const bool ok = guarded_event(plugin->on_event, event, &fault);
        dispatching_.store(nullptr);
        if (!ok) {
            fail(*plugin, std::format("sml_plugin_event({}) {}", name, describe_fault(fault)));
        }
    }
}

std::size_t PluginManager::loaded_count() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(plugins_.begin(), plugins_.end(),
                      [](const auto& p) { return p->state == PluginState::Loaded; }));
}

} // namespace sml
