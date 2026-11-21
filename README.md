# sow-modloader

Native plugin loader and Dear ImGui overlay framework for *Middle-earth: Shadow of War* (Steam x64). Loads plugin DLLs from `x64/mods/` and exposes a versioned C API (logging, MinHook inline hooking, byte-pattern scanning, per-plugin INI config, and an in-game Direct3D 11 overlay). No game files are modified.

## How It Works

- **Proxy Entry:** Built as `winhttp.dll` placed beside `ShadowOfWar.exe`; forwards all exports to the system `winhttp.dll` (delay-loaded on first call, never inside `DllMain`).
- **Lifecycle Events:**
  1. `sml_plugin_load` runs early on a loader thread (hook system DLLs only).
  2. `SML_EVENT_GAME_READY` fires once plugins are loaded and the game creates its main window — scan patterns and hook game code here.
  3. `SML_EVENT_SHUTDOWN` fires best-effort on `ExitProcess` within `ShutdownTimeoutMs`, after the game has torn down its engine (not called on crashes).
- **Fault Isolation:** Any plugin that crashes or throws in an entry point, overlay draw callback, or queued game-thread task is disabled, its hooks are disabled and its panels removed, and the game continues running. Plugin hook detours, threads and window procedures are not guarded.
- **In-Game Overlay (`Insert`):** Direct3D 11 Dear ImGui shell window with an always-visible left `MODS` column, selected mod panel area, and game/loader version footer. Zero overhead while closed.
- **Code Stability Check (0.x):** Optionally fingerprints read-only executable sections at startup, game-ready, and shutdown (`VerifyCodeStability`).

## Folder Layout

```text
x64/
├── ShadowOfWar.exe
├── winhttp.dll                     loader
└── mods/
    ├── loader.ini                  loader settings (created on first run)
    ├── loader.log                  current run log
    ├── loader.old.log              previous run log
    ├── nemesis-tweaks/
    │   ├── nemesis-tweaks.dll      plugin (folder name = DLL name)
    │   └── nemesis-tweaks.ini      plugin settings
    └── skip-intro/
        ├── skip-intro.dll
        └── skip-intro.ini
```

Single DLLs placed directly in `mods/` also load and receive `mods/<Name>/` as their data folder.

## Settings (`mods/loader.ini`)

| Section / Key | Default | Description |
|---|---|---|
| `[General] LogLevel` | `info` | `trace`, `debug`, `info`, `warn`, or `error` |
| `[General] ShutdownTimeoutMs` | `2000` | Total shutdown handler budget in ms (`0`–`60000`) |
| `[General] VerifyCodeStability` | `true` | Logs whether executable sections changed between lifecycle stages |
| `[Overlay] Enabled` | `true` | Enables/disables the Direct3D 11 ImGui overlay |
| `[Overlay] ToggleKey` | `Insert` | `Insert`, `Delete`, `Home`, `End`, `PgUp`, `PgDn`, `Space`, `F1`–`F24`, `A`–`Z`, `0`–`9`, or hex VK (`0x2D`) |
| `[Plugins] <Name>` | `true` | Per-plugin enable/disable (new plugins auto-added as `true`) |
| `[LoadOrder] <N>` | *(optional)* | Ascending numeric load priority; unlisted plugins follow alphabetically |

*Note: `loader.ini` is rewritten when new plugins are discovered; manual comments are not preserved.*

## Writing a Plugin

Include [`include/sml/plugin_api.h`](include/sml/plugin_api.h) (plain C, no link library required).

```cpp
#include <sml/plugin_api.h>

static const SmlHost* g_host;

SML_EXPORT const SmlPluginInfo* sml_plugin_info(void) {
    static const SmlPluginInfo info = {SML_API_VERSION, "My plugin", "1.0.0", "me", nullptr};
    return &info;
}

SML_EXPORT bool sml_plugin_load(const SmlHost* host) {
    g_host = host;
    host->log(host, SML_LOG_INFO, "Loaded on game %u.%u",
              host->game_version.major, host->game_version.minor);
    return true;
}

SML_EXPORT void sml_plugin_event(SmlEvent event) {
    if (event == SML_EVENT_GAME_READY) {
        uintptr_t addr = 0;
        if (g_host->pattern_find(g_host, nullptr, "48 8B 05 ?? ?? ?? ?? E8", &addr) == SML_OK) {
            // host->hook_create + host->hook_enable
        }
    }
}
```

### Overlay Panels

Compile the exact Dear ImGui core sources vendored in `thirdparty/imgui` (`static_assert(SML_IMGUI_VERSION == IMGUI_VERSION_NUM)`), register with `host->ui_register_panel_ex` and `SML_UI_LAYOUT_INIT`, and bind the loader's context/allocators on the first draw call via `host->ui_imgui_context`.

- **Render-thread rule:** Panel callbacks only draw (do not call `ImGui::Begin`/`End`). Mutate game state via `host->run_on_game_thread`.
- **Reserved hooks:** `user32!CreateWindowExW/A` and `kernel32!ExitProcess` belong to the loader (`SML_RESERVED_TARGET`); use lifecycle events instead.
- **Forward compatibility:** Check `SML_HOST_HAS(host, field)` before calling newer host fields, and keep `SmlPluginInfo` strings in static storage.
- See [`examples/hello_plugin`](examples/hello_plugin) (installed as `mods/hello-plugin/`) and [`examples/overlay_panel`](examples/overlay_panel) (`mods/overlay-panel/`).

## Building

Requires Visual Studio 2022 (MSVC x64, C++20, MASM) and CMake ≥ 3.24. Third-party dependencies (`minhook`, `imgui`) are vendored in `thirdparty/` (no downloads).

```bash
cmake --preset msvc-x64
cmake --build --preset release
ctest --preset release
```

## Installing

```bash
cmake --install build --config Release --prefix "<game folder>/x64"
# Optional: also install example plugins
cmake --install build --config Release --prefix "<game folder>/x64" --component examples
```

Delete `x64/winhttp.dll` (and `x64/mods/` if desired) to uninstall.

## Repository Layout

| Path | Contents |
|---|---|
| `include/sml/` | Public C plugin API (`plugin_api.h`) |
| `loader/proxy/` | `winhttp.dll` export list and forwarding generator |
| `loader/src/` | Core loader, plugin manager, hooks, overlay, lifecycle |
| `examples/` | Minimal plugin and overlay panel examples |
| `tests/` | Unit tests, fault-injection test plugins, and end-to-end loader test |
| `thirdparty/` | Vendored MinHook v1.3.3 and Dear ImGui v1.93.0 |

## Documentation

- [docs/architecture.md](docs/architecture.md) — proxy entry, lifecycle, fault isolation, and D3D11 overlay internals
- [docs/plugin-development.md](docs/plugin-development.md) — C API 3 reference, ImGui panel setup, and `SOW_MODLOADER_DIR` CMake template

## License

GPL-3.0 ([LICENSE](LICENSE)) with plugin exception ([PLUGIN-EXCEPTION.txt](PLUGIN-EXCEPTION.txt)): loader modifications must remain open source; plugins using only `include/sml/plugin_api.h` may use any license. MinHook is BSD 2-Clause; Dear ImGui is MIT.
