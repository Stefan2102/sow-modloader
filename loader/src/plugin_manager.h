#pragma once

#include <sml/plugin_api.h>

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "host_api.h"

namespace sml {

enum class PluginState {
    Disabled, // turned off in loader.ini
    Rejected, // not a valid plugin (missing exports, API mismatch, load returned false)
    Loaded,   // running
    Failed,   // crashed or threw in one of its entry points; hooks disabled
};

std::string_view state_name(PluginState state) noexcept;

struct Plugin {
    std::string name; // file stem, also the key in loader.ini
    std::filesystem::path path;
    // Read by any thread (event dispatch, overlay); changed by the loader
    // thread while loading and by whichever thread sees a fault.
    std::atomic<PluginState> state{PluginState::Disabled};
    std::string reason; // why it is not loaded; written once, before state

    HMODULE module = nullptr;
    const SmlPluginInfo* info = nullptr;
    SmlPluginEventFn on_event = nullptr;

    PluginServices services;
    std::unique_ptr<PluginContext> context;
};

struct PluginCandidate {
    std::string name;
    std::filesystem::path path;
};

// Finds mods/<Name>.dll and mods/<Name>/<Name>.dll. When a name appears in
// both forms the folder form wins. Results are sorted by name.
std::vector<PluginCandidate> discover_plugins(const std::filesystem::path& mods_dir);

// Orders candidates: names listed in [LoadOrder] (by ascending numeric key)
// first, then the rest alphabetically.
std::vector<PluginCandidate> apply_load_order(std::vector<PluginCandidate> candidates,
                                              const Ini& settings);

class PluginManager {
public:
    explicit PluginManager(std::filesystem::path mods_dir);
    ~PluginManager();
    PluginManager(const PluginManager&) = delete;
    PluginManager& operator=(const PluginManager&) = delete;

    // Discovers and loads plugins. Plugins missing from [Plugins] are added
    // as enabled; returns true if `settings` was changed and should be saved.
    bool load_all(Ini& settings);

    // Sends an event to every loaded plugin that exports sml_plugin_event,
    // one plugin at a time in load order. Dispatches never overlap: a
    // shutdown that starts while game-ready is still being sent waits for
    // it (the caller bounds the wait).
    void dispatch(SmlEvent event);

    // The plugin whose event handler is running right now, or null. Lets
    // another thread name a plugin that does not return.
    const Plugin* dispatching() const noexcept { return dispatching_.load(); }

    // Disables the loaded plugin that owns `owner`, e.g. after one of its
    // overlay panels or tasks crashed. Any thread. Returns false if no such
    // plugin runs.
    bool fail_owner(hooks::Owner owner, std::string_view what);

    const std::vector<std::unique_ptr<Plugin>>& plugins() const noexcept { return plugins_; }
    std::size_t loaded_count() const noexcept;

private:
    void load_one(Plugin& plugin);
    void reject(Plugin& plugin, std::string reason, bool unload);
    void fail(Plugin& plugin, std::string reason);
    // Removes the plugin's hooks before it is unloaded; returns false if any
    // is still installed.
    bool remove_hooks(Plugin& plugin);
    // Disables the hooks of a plugin that stays loaded, keeping their
    // trampolines alive.
    void disable_hooks(Plugin& plugin);
    void unload(Plugin& plugin);

    std::filesystem::path mods_dir_;
    std::vector<std::unique_ptr<Plugin>> plugins_;
    std::atomic<const Plugin*> dispatching_{nullptr};
    std::mutex dispatch_mutex_;
    std::mutex fail_mutex_;
};

} // namespace sml
