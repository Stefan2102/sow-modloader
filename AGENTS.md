# AGENTS.md — sow-modloader

## Build & Test
```bash
cmake --preset msvc-x64
cmake --build --preset release
ctest --preset release --output-on-failure
```
- Toolchain: MSVC 2022 x64, C++20, MASM, CMake ≥ 3.24, static CRT (`/MT`), `/W4 /permissive- /utf-8`.
- Vendored deps in `thirdparty/` (`minhook`, `imgui` v1.93.0); builds must remain offline.

## Core Invariants
- **`DllMain` safety:** Never load system `winhttp.dll` or plugins inside `DllMain`; spawn the loader thread and delay-load system exports on first call.
- **C API compatibility (`include/sml/plugin_api.h`):** Keep plain C, append-only `SmlHost` (never reorder/remove fields), guard newer fields with `SML_HOST_HAS`, and keep `SML_IMGUI_VERSION == IMGUI_VERSION_NUM` (`19300`) strictly enforced.
- **C API versioning:** A field appended after an API version shipped bumps `SML_API_VERSION` and is marked with that version in the header.
- **Fault isolation:** Run all plugin entry points, overlay draw callbacks, and `run_on_game_thread` tasks through `guard::call` (SEH + C++ `try/catch`); disable faulting plugins and their hooks, and drop their panels/tasks, without crashing the game.
- **No locks at exit:** Nothing may take a lock in `DLL_PROCESS_DETACH` or a static destructor; threads killed at exit may hold it.
- **Reserved game hooks:** Loader owns `user32!CreateWindowExW/A` and `kernel32!ExitProcess` (enforced in `hooks::create`) — plugins use `SML_EVENT_GAME_READY` and `SML_EVENT_SHUTDOWN`.
- **Game thread:** Game-thread work runs only from the game's top-level message loop, never from its nested loops (`docs/architecture.md`).
- **Overlay conventions (`loader/src/overlay.cpp`):** Single borderless shell window (`ImGuiWindowFlags_NoTitleBar`), always-visible left `MODS` column (even with 1 mod), pure neutral dark backgrounds (`r == g == b`) with minimal gold accents only for headers, active mod bar/label, checkmarks, and active grabs.
- **Plugin naming:** Use hyphenated names for installed plugin folders/DLLs/INIs (`mods/<mod-name>/<mod-name>.dll`).

## Docs & Repo Hygiene
- Keep `README.md` and `docs/` (`docs/architecture.md`, `docs/plugin-development.md`) compact and accurate.
- Run `ctest --preset release` after every loader change; never commit `build/`, `*.pdb`, `*.log`, or IDA databases.
