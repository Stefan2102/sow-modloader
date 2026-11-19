#pragma once

#include <sml/plugin_api.h>

#include <cstdint>
#include <functional>
#include <string_view>

#include "hooks.h"

// The loader's in-game ImGui overlay: a Direct3D 11 Present hook that draws
// one window per panel registered through the plugin API.
namespace sml::overlay {

struct Settings {
    bool enabled = true;
    unsigned int toggle_key = 0x2D; // VK_INSERT
};

// Parses a key name: Insert, Delete, Home, End, PgUp, PgDn, F1..F24, A..Z,
// 0..9, or a hexadecimal virtual-key code such as 0x2D. `key` is untouched
// when the name is not recognised.
bool parse_key(std::string_view text, unsigned int& key) noexcept;

// Installs the Present/Present1/ResizeBuffers hooks and prepares the panel
// list. Call once at game-ready, on the thread that created the game window.
// When disabled, nothing is hooked and panels are never drawn.
void initialize(const Settings& settings);

// See SmlHost::ui_register_panel. `plugin_name` is used in log messages.
SmlStatus add_panel(hooks::Owner owner, std::string_view plugin_name, const SmlHost* host,
                    const char* title, std::uint32_t imgui_version, SmlUiPanelDrawFn draw,
                    void* user);

// The loader's ImGui context and allocator functions, for a plugin that
// compiled the same ImGui sources into its own DLL.
SmlStatus imgui_context(void** context, SmlUiAllocFn* alloc, SmlUiFreeFn* free_fn, void** user);

// Queues a function for the game's window thread.
SmlStatus queue_task(hooks::Owner owner, const SmlHost* host, SmlUiTaskFn fn, void* user);

// Removes every panel and queued task of a plugin.
void remove_owner(hooks::Owner owner);

// Called when a panel or queued task crashes or throws. The loader points
// this at the plugin manager so the plugin is disabled like any other entry
// point that faults.
using FaultHandler = std::function<void(hooks::Owner, unsigned long)>;
void set_fault_handler(FaultHandler handler);

} // namespace sml::overlay
