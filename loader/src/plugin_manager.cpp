#include "plugin_manager.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <map>
#include <system_error>

#include "guard.h"
#include "hooks.h"
#include "log.h"
#include "overlay.h"
#include "text.h"

namespace sml {

namespace {

constexpr std::string_view kPluginsSection = "Plugins";
constexpr std::string_view kLoadOrderSection = "LoadOrder";

/// --- Guarded calls into plugin code ---------------------------------------
// A crash or C++ exception inside a plugin entry point is caught, reported
// and the plugin is disabled instead of taking the game down with it.

struct InfoCall {
    SmlPluginInfoFn fn;
    const SmlPluginInfo* result;
};

struct LoadCall {
    SmlPluginLoadFn fn;
    const SmlHost* host;
    bool result;
};

struct EventCall {
    SmlPluginEventFn fn;
    SmlEvent event;
};

bool guarded_info(InfoCall& call, guard::Fault& fault) {
    return guard::call(
        [](void* c) {
            auto* p = static_cast<InfoCall*>(c);
            p->result = p->fn();
        },
        &call, fault);
}

bool guarded_load(LoadCall& call, guard::Fault& fault) {
    return guard::call(
        [](void* c) {
            auto* p = static_cast<LoadCall*>(c);
            p->result = p->fn(p->host);
        },
        &call, fault);
}

bool guarded_event(EventCall& call, guard::Fault& fault) {
    return guard::call(
        [](void* c) {
            auto* p = static_cast<EventCall*>(c);
            p->fn(p->event);
        },
        &call, fault);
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

    // The plugin's DllMain runs inside LoadLibrary. Windows catches a crash
    // there itself and LoadLibrary fails with ERROR_DLL_INIT_FAILED, the
    // same as when DllMain returns FALSE.
    HMODULE module =
        LoadLibraryExW(plugin.path.c_str(), nullptr,
                       LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (module == nullptr) {
        const DWORD error = GetLastError();
        reject(plugin,
               error == ERROR_DLL_INIT_FAILED
                   ? std::string("its DllMain failed or crashed (LoadLibrary error 1114)")
                   : std::format("LoadLibrary failed with error {}", error),
               false);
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

    guard::Fault fault;
    InfoCall info_call{info_fn, nullptr};
    if (!guarded_info(info_call, fault)) {
        fail(plugin, "sml_plugin_info " + guard::describe(fault));
        return;
    }
    const SmlPluginInfo* info = info_call.result;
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
    LoadCall load_call{load_fn, &plugin.context->host, false};
    if (!guarded_load(load_call, fault)) {
        fail(plugin, "sml_plugin_load " + guard::describe(fault));
        return;
    }
    if (!load_call.result) {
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
    plugin.reason = std::move(reason);
    plugin.state = PluginState::Rejected;
    log::error("Rejected '{}': {}", plugin.name, plugin.reason);
    // Panels go even when the DLL has to stay loaded: a rejected plugin
    // must not be drawn or called again.
    overlay::remove_owner(plugin.services.owner);
    if (unload_plugin) {
        unload(plugin);
    }
}

// A crashed plugin stays loaded: its threads or callbacks registered
// elsewhere may still run its code. Its hooks are disabled, not removed:
// removing frees the trampolines, and a game thread that already entered
// one of its detours would then call freed memory through `original`.
// Runs on whichever thread saw the fault, and disables the hooks right away
// (MinHook suspends the other threads while it patches).
void PluginManager::fail(Plugin& plugin, std::string reason) {
    {
        std::lock_guard lock(fail_mutex_);
        if (plugin.state.load() == PluginState::Failed) {
            return;
        }
        plugin.reason = std::move(reason);
        plugin.state = PluginState::Failed;
    }
    log::error("Disabled '{}': {}", plugin.name, plugin.reason);
    overlay::remove_owner(plugin.services.owner);
    disable_hooks(plugin);
}

bool PluginManager::fail_owner(hooks::Owner owner, std::string_view what) {
    for (auto& plugin : plugins_) {
        if (plugin->services.owner == owner && plugin->state.load() == PluginState::Loaded) {
            fail(*plugin, std::string(what));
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

void PluginManager::disable_hooks(Plugin& plugin) {
    const hooks::DisableResult result = hooks::disable_owner(plugin.services.owner);
    if (result.disabled != 0) {
        log::info("Disabled {} hook(s) of '{}'", result.disabled, plugin.name);
    }
    if (result.failed != 0) {
        log::error("{} hook(s) of '{}' could not be disabled and stay active", result.failed,
                   plugin.name);
    }
}

void PluginManager::unload(Plugin& plugin) {
    overlay::remove_owner(plugin.services.owner);
    if (plugin.module == nullptr) {
        return;
    }
    // A crash in the plugin's DllMain during detach is caught by Windows.
    FreeLibrary(plugin.module);
    plugin.module = nullptr;
    plugin.info = nullptr;
    plugin.on_event = nullptr;
}

void PluginManager::dispatch(SmlEvent event) {
    std::lock_guard lock(dispatch_mutex_);
    const std::string name = event_name(event);
    for (auto& plugin : plugins_) {
        if (plugin->state.load() != PluginState::Loaded || plugin->on_event == nullptr) {
            continue;
        }
        log::debug("Sending {} to '{}'", name, plugin->name);
        dispatching_.store(plugin.get());
        guard::Fault fault;
        EventCall call{plugin->on_event, event};
        const bool ok = guarded_event(call, fault);
        dispatching_.store(nullptr);
        if (!ok) {
            fail(*plugin, std::format("sml_plugin_event({}) {}", name, guard::describe(fault)));
        }
    }
}

std::size_t PluginManager::loaded_count() const noexcept {
    return static_cast<std::size_t>(
        std::count_if(plugins_.begin(), plugins_.end(),
                      [](const auto& p) { return p->state.load() == PluginState::Loaded; }));
}

} // namespace sml
