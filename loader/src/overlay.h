#pragma once

#include <sml/plugin_api.h>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "hooks.h"

// The loader's in-game ImGui overlay (a Direct3D 11 Present hook drawing the
// panels plugins register) and the game-thread task bridge.
//
// The bridge does not depend on the overlay: it subclasses the game window
// as soon as the window exists and runs queued tasks from the game's
// top-level message loop.
namespace sml::overlay {

struct Settings {
    bool enabled = true;
    unsigned int toggle_key = 0x2D; // VK_INSERT
};

// Parses a key name: Insert, Delete, Home, End, PgUp, PgDn, F1..F24, A..Z,
// 0..9, or a hexadecimal virtual-key code such as 0x2D. `key` is untouched
// when the name is not recognised.
bool parse_key(std::string_view text, unsigned int& key) noexcept;

// Creates a throwaway Direct3D 11 device to find the swap chain methods and
// installs the Present/Present1/ResizeBuffers hooks. Call once from the
// loader's startup thread, before the game creates its swap chain. When
// disabled, nothing is hooked and panels are never drawn.
void initialize(const Settings& settings);

// The game's main window exists. `main_loop_slot` is the stack address that
// held the return address of the game's CreateWindowExW call; the game
// calls DispatchMessageW from the same function with the same stack
// pointer, so the slot tells its top-level message loop apart from nested
// ones. Pass 0 when unknown (the window was found after the fact, from
// another thread): tasks then run from any message loop. Only the first
// call has an effect.
void attach_game_window(void* window, std::uintptr_t main_loop_slot);

// The game's main window, or null before attach_game_window.
void* game_window() noexcept;

// From now on run_on_game_thread fails: the game's message loop has ended.
void begin_shutdown() noexcept;

// See SmlHost::ui_register_panel(_ex). `layout` may be null (version check
// only). `plugin_name` is used in log messages.
SmlStatus add_panel(hooks::Owner owner, std::string_view plugin_name, const SmlHost* host,
                    const char* title, std::uint32_t imgui_version, const SmlUiLayout* layout,
                    SmlUiPanelDrawFn draw, void* user);

// The loader's ImGui context and allocator functions, for a plugin that
// compiled the same ImGui sources into its own DLL.
SmlStatus imgui_context(void** context, SmlUiAllocFn* alloc, SmlUiFreeFn* free_fn, void** user);

// True while the menu is open and actually drawing. Any thread.
bool is_visible() noexcept;

// Queues a function for the game's main thread. See SmlHost::run_on_game_thread.
SmlStatus queue_task(hooks::Owner owner, const SmlHost* host, SmlUiTaskFn fn, void* user);

// Removes every panel and queued task of a plugin. Dropped tasks are not called.
void remove_owner(hooks::Owner owner);

// Number of panels a plugin has registered (for tests and diagnostics).
std::size_t panel_count(hooks::Owner owner);

// Called on the faulting thread when a panel or queued task crashes or
// throws; `what` describes the fault. The loader points this at the plugin
// manager so the plugin is disabled like any other entry point that faults.
using FaultHandler = std::function<void(hooks::Owner, const std::string& what)>;
void set_fault_handler(FaultHandler handler);

} // namespace sml::overlay
