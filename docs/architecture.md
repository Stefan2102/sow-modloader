# Architecture — sow-modloader

## Lifecycle & Entry (`loader/proxy/`, `loader/src/loader.cpp`)

1. **Proxy load:** `ShadowOfWar.exe` statically imports `winhttp.dll`. Windows loads `x64/winhttp.dll` first; `loader/proxy/forwarder.cpp` + MASM stubs lazily load the real `System32\winhttp.dll` on first export call (never inside `DllMain`).
2. **Startup thread:** `DllMain` starts one worker thread (`loader.cpp`), which opens `mods/loader.log`, reads `mods/loader.ini`, installs the loader hooks first (`user32!CreateWindowExW/A`, `kernel32!ExitProcess`), creates the throwaway D3D11 device that installs the overlay frame hooks, then discovers plugins in `mods/`.
3. **Game window:** The exe creates exactly one top-level window, from its main thread, in the function that then runs its message loop (IDA, v1.0.8874.0: `CreateWindowExW` at `0x140C253AA` and `DispatchMessageW` at `0x140C2589A`, both in `sub_140C24DB0` at the same stack depth). The `CreateWindowExW` detour accepts only a top-level window created from exe code; a window that predates the hooks is found by `EnumWindows` only if its instance and class module are the exe.
4. **Ready gate (`ready_gate.cpp`):** `SML_EVENT_GAME_READY` fires exactly once, when **both** plugin loading is complete and the game window exists; the engine is initialising from then on. `is_game_ready` turns true after every plugin got the event.
5. **Shutdown (`ExitProcess` hook):** WinMain returns after destroying the window and engine; `exit()` runs the exe's static destructors, then `ExitProcess`. `SML_EVENT_SHUTDOWN` is then dispatched on a worker thread bounded by `[General] ShutdownTimeoutMs` (default `2000` ms), after any in-flight GAME_READY dispatch. Nothing runs at `DLL_PROCESS_DETACH`.

## Plugin Discovery & Fault Isolation (`plugin_manager.cpp`, `hooks.cpp`, `guard.cpp`)

- **Discovery:** Scans `mods/<name>/<name>.dll` (preferred) and loose `mods/<name>.dll`, ordered by `[LoadOrder]` then alphabetically. Each plugin gets data directory `mods/<name>/` and settings file `mods/<name>/<name>.ini`.
- **Ownership:** Every MinHook hook, overlay panel, and queued task is tagged with an integer `hooks::Owner`.
- **Guards:** `sml_plugin_info`, `sml_plugin_load`, `sml_plugin_event`, panel callbacks and `run_on_game_thread` tasks run through `guard::call`: SEH `__try/__except` around a C++ `try/catch`, with `_resetstkoflw()` after a stack overflow. A plugin `DllMain` crash is caught by Windows (`LoadLibrary` error 1114) and the plugin is rejected.
- **On a fault:** on the faulting thread, the plugin is marked failed, its panels and queued tasks are dropped, and its hooks are disabled — kept created so trampolines stay valid for threads already inside a detour; removed only when a plugin is unloaded. The game continues.
- **Not isolated:** plugin hook detours, plugin threads and plugin window procedures; disabling a plugin does not stop a thread already inside its detour.
- **Reserved targets:** `hooks::create` refuses plugin hooks on `CreateWindowExW/A`, `ExitProcess`, `ntdll!RtlExitUserProcess` and `win32u!NtUserCreateWindowEx` (`SML_RESERVED_TARGET`). One hook per target address (`SML_ALREADY_HOOKED`).

## Game-Thread Bridge (`overlay.cpp`)

- The game window is subclassed (`GWLP_WNDPROC`) on its own thread inside the `CreateWindowExW` detour, independent of the overlay.
- `run_on_game_thread` posts `WM_APP + 0x51`. The game also runs nested `PeekMessageW` loops inside its own code (e.g. `sub_1406EE5D0`), so tasks run only when the stack slot that held `CreateWindowExW`'s return address now holds the return address of a `call [DispatchMessageW]`: the top-level loop. A nested loop defers them to a 15 ms timer. If the top-level loop is never recognised within 2 s, or the window predated the hooks, tasks run from any loop (logged).
- Fails with `SML_FAILED` once the window is gone or shutdown began, `SML_NOT_INITIALIZED` before the window exists. A faulting task's owner is skipped for the rest of the batch.

## Direct3D 11 Overlay (`overlay.cpp`)

- **Hooking:** MinHook detours on `IDXGISwapChain::Present`, `Present1`, `ResizeBuffers`, and `ResizeBuffers1`, installed on the startup thread (skipped when `[Overlay] Enabled = false`). The game presents via `IDXGISwapChain::Present` on a separate render thread; `DXGI_PRESENT_TEST` calls are not drawn.
- **Rendering:** One Dear ImGui v1.93.0 context, created on the first `Present` of the swap chain whose `OutputWindow` is the game window (others are ignored). Draws a single borderless dark/gold shell window with an always-visible left `MODS` column; restores the game's bound render target afterwards. While closed, `Present` forwards immediately.
- **Input:** while the menu is open and drawing, the subclass translates input on the window thread (modifiers via `GetKeyState`, mouse capture) into a queue applied on the render thread, and swallows game input (`WM_INPUT` still reaches `DefWindowProc`). A faulting panel's ImGui stacks are wound back (`ErrorRecoveryTryToRecoverState`); an overlay fault or swap-chain bind failure disables drawing and closes the menu on the window thread.

## Code Stability Check (`code_check.cpp`)

Hashes read-only executable pages per page at startup, game-ready, and shutdown when `[General] VerifyCodeStability = true`. Pages overlapping any range a hook ever patched are excluded, so only changes made outside the loader are reported.
