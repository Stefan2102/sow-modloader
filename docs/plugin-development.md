# Plugin Development — sow-modloader (API 3)

## Project Setup (`SOW_MODLOADER_DIR`)

Plugins are Windows x64 DLLs (C++20, static CRT `/MT`, hyphenated artifact name `mods/<mod-name>/<mod-name>.dll`) that reference `sow-modloader` via CMake — no vendoring or link library required:

```cmake
set(SOW_MODLOADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../sow-modloader"
    CACHE PATH "Path to the sow-modloader repository")

add_library(sml_api INTERFACE)
target_include_directories(sml_api INTERFACE "${SOW_MODLOADER_DIR}/include")

# Only needed if the plugin registers an ImGui overlay panel:
add_library(imgui_core STATIC
    "${SOW_MODLOADER_DIR}/thirdparty/imgui/imgui.cpp"
    "${SOW_MODLOADER_DIR}/thirdparty/imgui/imgui_draw.cpp"
    "${SOW_MODLOADER_DIR}/thirdparty/imgui/imgui_tables.cpp"
    "${SOW_MODLOADER_DIR}/thirdparty/imgui/imgui_widgets.cpp")
target_include_directories(imgui_core PUBLIC "${SOW_MODLOADER_DIR}/thirdparty/imgui")
target_compile_options(imgui_core PRIVATE /W0)
```

## Required Exports (`include/sml/plugin_api.h`)

| Export | Required | Notes |
|---|---|---|
| `sml_plugin_info()` | Yes | Return static `SmlPluginInfo` (`api_version = SML_API_VERSION`) |
| `sml_plugin_load(host)` | Yes | Load config, register panel, hook system DLLs; return `false` to unload |
| `sml_plugin_event(event)` | No | Scan patterns and hook game functions on `SML_EVENT_GAME_READY` |

## Host Services (`SmlHost`)

| Service | Usage |
|---|---|
| `log` | Formatted UTF-8 logging into `mods/loader.log` tagged with plugin name |
| `hook_create` / `enable` / `disable` / `remove` | MinHook inline hooks (created disabled; auto-disabled on fault, removed on unload); one hook per target, reserved loader targets refused |
| `module_info` / `pattern_find` / `pattern_find_all` | Executable-section byte-pattern scanning (`??` wildcards) + `sml_rip_target` helper |
| `config_get` / `config_set` / `plugin_dir` | Per-plugin INI at `mods/<name>/<name>.ini` (writes immediately) |
| `ui_register_panel_ex` (API 3) / `ui_register_panel` / `ui_imgui_context` | Register a panel in the `Insert` overlay; `_ex` with `SML_UI_LAYOUT_INIT` also checks the ImGui type layout |
| `run_on_game_thread` | Run work on the game's main thread, from its top-level message loop between frames |
| `ui_overlay_visible` | True while the menu is open and drawing; check it before acting on `GetAsyncKeyState`/XInput polls |
| `game_window` (API 3) | The game's main window (`HWND`), or null before it exists |

## Rules & Pitfalls

- **Lifecycle:** game code waits for `SML_EVENT_GAME_READY` (the engine does not exist before). In `SML_EVENT_SHUTDOWN` the game is already torn down: touch no game objects; `run_on_game_thread` fails.
- **Never create a second ImGui context** or call `ImGui::Begin`/`End` inside a panel callback; bind the loader's context and allocators once via `ui_imgui_context`.
- **Never mutate game state from the render thread:** pass shared state via atomics/mutexes or queue work with `run_on_game_thread`. Free a task's `user` yourself on any status but `SML_OK`.
- **Check `SML_HOST_HAS(host, field)`** before calling fields newer than the oldest loader API you support; always for `ui_overlay_visible`, which was added after API 2 shipped.
- **Not crash-guarded:** your hook detours, threads and window procedures. A crash there crashes the game.
- **Reserved hooks:** `CreateWindowExW/A`, `ExitProcess` and what they lead to are refused with `SML_RESERVED_TARGET`; use the lifecycle events, and do not patch import tables instead.
- **LTCG game hooks:** *Shadow of War* is LTCG-compiled; always inspect caller disassembly for live volatile registers before installing a C++ detour.
