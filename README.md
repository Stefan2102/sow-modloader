# sow-modloader

Native plugin loader for *Middle-earth: Shadow of War* (64-bit Steam build).

It loads plugin DLLs from a `mods` folder next to the game. Plugins get a small,
versioned C API with logging, function hooking, byte-pattern scanning and
per-plugin settings. No game files are modified.

## How it works

- The loader is a `winhttp.dll` placed next to `ShadowOfWar.exe`. The game
  imports `winhttp.dll`, and Windows loads the copy from the game folder
  first. Every winhttp function is forwarded to the system library. The
  system DLL is loaded on the first call to one of them, like a delay-loaded
  import, never from `DllMain`.
- `DllMain` only starts a thread. That thread reads `mods/loader.ini`, opens
  `mods/loader.log` and loads the plugins.
- The game's code is protected and only unpacked at runtime. Plugins
  therefore get an explicit **game ready** event once the plugins are loaded
  and the game has created its first window. Patterns can be scanned and
  game functions hooked from then on. Normally the event arrives on the
  game's thread before window creation returns; nothing ever waits for the
  loader on the game's thread.
- A **shutdown** event is sent when the game calls `ExitProcess`. It is
  best-effort and time-limited (`ShutdownTimeoutMs`): a plugin that does not
  return cannot keep the game from closing. It is not sent on a crash.
- A plugin that crashes in one of its entry points is disabled, its hooks are
  removed and the game keeps running. The reason is written to the log.
  Plugins that are rejected, or that decline to load, are unloaded again.
- The loader can draw an **in-game menu** with Dear ImGui over the game's
  Direct3D 11 output. Plugins add panels to it; `Insert` (configurable) opens
  and closes the whole menu. The menu is one shell window: a panel list, the
  selected panel's content, and a footer with the game and loader versions.
  It opens at 1180x760, can be resized and moved, and writes no settings file,
  so every launch starts from the same size and centered. While it is closed
  the game is untouched: the loader only forwards its frame.
- While the version is 0.x the loader also checks, and logs, whether the
  game's code changed after the game-ready event (`VerifyCodeStability`). A
  plugin that patches game code makes the shutdown check report a change; the
  check cannot tell that apart from the game finishing its own unpacking.

## Building

Requires Visual Studio 2022 (MSVC, C++20) and CMake 3.24 or newer.

Run `build.bat` (optionally `build.bat Debug`). It configures, builds and runs
the tests, then waits for a key press so the result stays readable.

The same steps by hand:

```bash
cmake --preset msvc-x64
cmake --build --preset release
ctest --preset release
```

Third-party code is vendored in `thirdparty/` (see `thirdparty/README.md`).
No downloads happen during the build.

## Installing

Copy `build/loader/Release/winhttp.dll` into the game's `x64` folder (the
folder that contains `ShadowOfWar.exe`). Alternatively, install it with CMake,
passing your game folder:

```bash
cmake --install build --config Release --prefix "<game folder>/x64"
```

To also install the example plugin:

```bash
cmake --install build --config Release --prefix "<game folder>/x64" --component examples
```

To uninstall, delete `x64/winhttp.dll`. The `x64/mods` folder holds plugins,
settings and logs; delete it too if you no longer need them. To remove one
plugin, delete its folder.

## Folder layout

```
x64/
├── ShadowOfWar.exe
├── winhttp.dll                 the loader
└── mods/
    ├── loader.ini              loader settings (created on first run)
    ├── loader.log              log of the current run
    ├── loader.old.log          log of the previous run
    ├── skip_intro/
    │   ├── skip_intro.dll      a plugin: folder name = DLL name
    │   └── skip_intro.ini      its settings, written through the API
    └── BiggerPlugin/
        ├── BiggerPlugin.dll
        └── helper.dll          its dependencies, found automatically
```

Every plugin's folder is also its data folder (`mods/<PluginName>/`), so a
plugin and everything it writes stay together, and removing a plugin means
deleting one folder. Its settings file is named after the plugin:
`mods/<PluginName>/<PluginName>.ini`. A plugin placed directly in `mods/` as a
single DLL still loads and gets the same data folder, but the folder layout
keeps things tidy. An older `settings.ini` is not read.

## loader.ini

```ini
[General]
; trace, debug, info, warn or error
LogLevel = info
; milliseconds plugins get, in total, to handle the shutdown event (0-60000)
ShutdownTimeoutMs = 2000
; fingerprint the game's code at startup, game-ready and shutdown and log
; whether it changed (costs a fraction of a second at each point)
VerifyCodeStability = true

[Overlay]
; draw the in-game menu at all; plugins can still load with it turned off
Enabled = true
; Insert, Delete, Home, End, PgUp, PgDn, Space, F1..F24, A..Z, 0..9,
; or a hexadecimal virtual-key code such as 0x2D
ToggleKey = Insert

[Plugins]
; true/false per plugin; new plugins are added here as enabled
SimplePlugin = true
BiggerPlugin = false

[LoadOrder]
; optional: plugins listed here load first, by ascending number;
; all others follow alphabetically
1 = BiggerPlugin
2 = SimplePlugin
```

The loader rewrites this file when it adds new plugins, and comments are not
kept.

## Writing a plugin

Include [`include/sml/plugin_api.h`](include/sml/plugin_api.h). It is the only
header you need, and it documents every function. A minimal plugin:

```cpp
#include <sml/plugin_api.h>

static const SmlHost* g_host;

SML_EXPORT const SmlPluginInfo* sml_plugin_info(void) {
    static const SmlPluginInfo info = {SML_API_VERSION, "My plugin", "1.0.0", "me", nullptr};
    return &info;
}

SML_EXPORT bool sml_plugin_load(const SmlHost* host) {
    g_host = host;
    host->log(host, SML_LOG_INFO, "Hello from game %u.%u", host->game_version.major,
              host->game_version.minor);
    return true; // false = do not keep this plugin loaded
}

SML_EXPORT void sml_plugin_event(SmlEvent event) {
    if (event == SML_EVENT_GAME_READY) {
        uintptr_t address = 0;
        if (g_host->pattern_find(g_host, nullptr, "48 8B 05 ?? ?? ?? ?? E8", &address) == SML_OK) {
            // hook_create + hook_enable here
        }
    }
}
```

Rules of thumb:

- In `sml_plugin_load`, only hook functions in system DLLs. Scan and hook
  game code on `SML_EVENT_GAME_READY`.
- Use patterns rather than fixed addresses, and check `host->game_version`
  when your plugin depends on a specific game build.
- `user32!CreateWindowExW`, `user32!CreateWindowExA` and
  `kernel32!ExitProcess` are hooked by the loader itself. Use the game-ready
  and shutdown events instead of hooking them.
- Check `SML_HOST_HAS(host, field)` before using API additions newer than the
  version you build against.
- Keep the shutdown handler short. It shares a time limit with all other
  plugins and is not called if the game crashes.
- If `sml_plugin_load` returns false, stop any threads you started first: the
  loader unloads the DLL right after.
- Keep `SmlPluginInfo` and its strings in static storage.

A complete example is in [`examples/hello_plugin`](examples/hello_plugin). It
adds a suffix to the window title, set in its `hello_plugin.ini`, and logs
message boxes.

### Overlay panels

A plugin can add a panel to the loader's in-game menu. Panels are listed by
title on the left of the shell window; the selected panel draws in the
content area. The panel callback runs on the game's render thread, between
the game's frame and the present call, so it must only draw. Change game
state through `run_on_game_thread`, which runs the function on the game's
window thread (the thread gameplay code uses).

Panels use the Dear ImGui version vendored in `thirdparty/imgui`; compile
those core sources into the plugin and check the version at build time. The
first draw call takes the loader's context and allocators:

```cpp
#include <sml/plugin_api.h>
#include <imgui.h>

static_assert(SML_IMGUI_VERSION == IMGUI_VERSION_NUM, "wrong Dear ImGui version");

static const SmlHost* g_host;
static bool g_imgui_ready;

static void draw(const SmlHost*, void*) {
    if (!g_imgui_ready) {
        void* context = nullptr;
        SmlUiAllocFn alloc = nullptr;
        SmlUiFreeFn free_fn = nullptr;
        void* user = nullptr;
        if (g_host->ui_imgui_context(g_host, &context, &alloc, &free_fn, &user) != SML_OK) {
            return;
        }
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(context));
        ImGui::SetAllocatorFunctions(alloc, free_fn, user);
        g_imgui_ready = true;
    }
    ImGui::TextUnformatted("Hello");
}

SML_EXPORT bool sml_plugin_load(const SmlHost* host) {
    g_host = host;
    return host->ui_register_panel(host, "My panel", SML_IMGUI_VERSION, &draw, nullptr) == SML_OK;
}
```

The loader owns the window: do not call `ImGui::Begin`/`End` in the panel, do
not set its position or size, and do not assume the full screen. The panel
draws into the shell's content region, which already has padding and scrolls
when the content is taller than the window. A plugin built against another
ImGui version is refused and the reason is logged. A panel that crashes or
throws disables its plugin, like any other entry point.
[`examples/overlay_panel`](examples/overlay_panel) is a complete minimal
panel.

To build a plugin outside this repository, any compiler that produces a
Windows x64 DLL works. Add `include/` to the include path and, for a panel,
the vendored ImGui core sources. Nothing needs to be linked.

## Repository layout

| Path | Contents |
|------|----------|
| `include/sml/` | public plugin API |
| `loader/proxy/` | winhttp export list (`Name` or `Name = failure value`) and the forwarding generator |
| `loader/src/` | loader services, plugin manager, lifecycle |
| `examples/` | example plugins |
| `tests/` | unit tests, test plugins and an end-to-end loader test |
| `thirdparty/` | vendored dependencies |

## License

sow-modloader is licensed under the GNU General Public License version 3
([LICENSE](LICENSE)), with an additional permission for plugins
([PLUGIN-EXCEPTION.txt](PLUGIN-EXCEPTION.txt)). Changes to the loader itself
must stay open source. Plugins that interact with the loader only through
`include/sml/plugin_api.h` may use any license, including closed source.

MinHook, vendored in `thirdparty/minhook`, is BSD 2-Clause licensed, see
`thirdparty/minhook/LICENSE.txt`. Dear ImGui, vendored in
`thirdparty/imgui`, is MIT licensed, see `thirdparty/imgui/LICENSE.txt`.
