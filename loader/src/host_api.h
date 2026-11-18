#pragma once

#include <sml/plugin_api.h>

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "config.h"
#include "hooks.h"

namespace sml {

// Loader-side state behind one plugin's SmlHost table.
struct PluginServices {
    hooks::Owner owner = hooks::kLoaderOwner;
    std::string name;
    std::filesystem::path data_dir;

    std::mutex config_mutex;
    std::optional<Ini> config; // loaded on first use
};

// The table handed to a plugin. `host` must stay the first member: host
// calls receive a pointer to it and recover the enclosing context.
struct PluginContext {
    SmlHost host;
    PluginServices* services;
};
static_assert(std::is_standard_layout_v<PluginContext>);
static_assert(offsetof(PluginContext, host) == 0);

// Allocates a context with a fully populated host table.
std::unique_ptr<PluginContext> make_plugin_context(PluginServices& services);

// Global facts the host table reports to every plugin.
void set_game_version(const SmlVersion& version) noexcept;
void set_game_ready(bool ready) noexcept;
bool game_ready() noexcept;

SmlVersion loader_version() noexcept;

} // namespace sml
