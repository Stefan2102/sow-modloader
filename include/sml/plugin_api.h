/*
 * sow-modloader plugin API.
 *
 * SPDX-License-Identifier: GPL-3.0-only WITH sow-modloader plugin exception
 * Plugins that use the loader only through this header may be distributed
 * under terms of their choice; see PLUGIN-EXCEPTION.txt.
 *
 * This is the only header a plugin needs. It is plain C so plugins can be
 * written in C, C++ or any language that can produce a Windows x64 DLL.
 *
 * A plugin is a DLL in its own folder, <game>/x64/mods/<name>/<name>.dll,
 * next to its settings and other files (a single mods/<name>.dll also
 * works). Use lower-case hyphenated names, e.g. mods/skip-intro/skip-intro.dll.
 * It exports:
 *
 *   SML_EXPORT const SmlPluginInfo* sml_plugin_info(void);      required
 *   SML_EXPORT bool sml_plugin_load(const SmlHost* host);        required
 *   SML_EXPORT void sml_plugin_event(SmlEvent event);            optional
 *
 * Lifecycle:
 *   1. sml_plugin_info is called to check the API version.
 *   2. sml_plugin_load runs early on a loader thread, while the game is
 *      still starting and its engine does not exist yet. Hook system DLL
 *      functions here; leave game code alone.
 *   3. SML_EVENT_GAME_READY is sent once, when both the loader has finished
 *      starting and the game has created its main window. The engine is
 *      being initialised from here on: scan for patterns and install game
 *      hooks. Normally it is sent on the game's main thread before window
 *      creation returns to the game; if the window appeared while plugins
 *      were still loading, it is sent from the loader's thread right after.
 *   4. SML_EVENT_SHUTDOWN is sent when the game calls ExitProcess. By then
 *      the game has destroyed its window, shut its engine down and run its
 *      static destructors: game objects must not be touched. Modules are
 *      still loaded, but the game's main thread no longer pumps messages,
 *      so run_on_game_thread fails. It is best-effort: it is not sent when
 *      the game crashes or is terminated, it runs on a loader thread, and
 *      plugins share a time limit ([General] ShutdownTimeoutMs in
 *      loader.ini, 2000 ms by default). If a plugin has not returned by
 *      then, the game exits anyway and later plugins are not notified.
 *
 * Threads:
 *   The game's main thread creates the window, pumps its messages and runs
 *   the game loop. Rendering and Present run on a separate render thread.
 *   run_on_game_thread queues work for the main thread; it runs between two
 *   frames of the game loop, never inside a nested message loop of the game.
 *
 * Overlay panels (API 2):
 *   The loader draws an in-game menu over the game's Direct3D 11 output. A
 *   plugin adds a window to it with ui_register_panel_ex (API 3) or
 *   ui_register_panel; it is drawn on the render thread, after the game has
 *   drawn its frame and before the frame is presented. The panel callback
 *   only draws: game state must not be changed from it. Queue such work with
 *   run_on_game_thread.
 *
 *   A panel is compiled against the exact Dear ImGui sources and imconfig.h
 *   the loader vendors (see thirdparty/README.md in sow-modloader): include
 *   the same ImGui sources in the plugin, check
 *   SML_IMGUI_VERSION == IMGUI_VERSION_NUM, register with
 *   SML_UI_LAYOUT_INIT, and call ui_imgui_context once before using any
 *   ImGui function:
 *
 *     ImGui::SetCurrentContext(static_cast<ImGuiContext*>(context));
 *     ImGui::SetAllocatorFunctions(alloc, free_fn, user);
 *
 *   Never create a second ImGui context. A plugin built against another
 *   ImGui version or layout is refused: registration returns
 *   SML_UNSUPPORTED and logs why.
 *
 * Fault isolation:
 *   sml_plugin_info, sml_plugin_load, sml_plugin_event, panel callbacks and
 *   run_on_game_thread tasks run under a crash and C++ exception guard. A
 *   plugin that crashes or throws in one of them is disabled: its hooks are
 *   disabled (not removed, so *original stays callable for a thread already
 *   inside a detour), its panels and queued tasks are dropped (a dropped
 *   task is never called, so its `user` is not freed), and it can no longer
 *   create or enable hooks. The DLL stays loaded.
 *   NOT guarded: the plugin's DllMain (a crash there makes LoadLibrary fail
 *   and the plugin is rejected), its hook detours, threads it creates and
 *   window procedures it installs. A crash in those crashes the game, and
 *   disabling a plugin does not stop a thread already inside its detour.
 *
 * Unloading:
 *   - A plugin rejected before sml_plugin_load runs (missing exports,
 *     sml_plugin_info returning NULL, unsupported API version) is unloaded.
 *   - If sml_plugin_load returns false, the plugin must first stop any
 *     threads and release anything else it started. The loader removes its
 *     panels and hooks and then unloads it.
 *   - Plugins are otherwise never unloaded while the game runs.
 *
 * Hooks:
 *   One hook per target address: hook_create on an address that is already
 *   hooked (by any plugin or the loader) returns SML_ALREADY_HOOKED. The
 *   loader owns user32!CreateWindowExW/A, kernel32!ExitProcess and the
 *   functions they lead to (ntdll!RtlExitUserProcess,
 *   win32u!NtUserCreateWindowEx); hook_create refuses them with
 *   SML_RESERVED_TARGET. Use SML_EVENT_GAME_READY / SML_EVENT_SHUTDOWN
 *   instead, and do not patch import tables to get around this.
 *
 * Strings and memory:
 *   - The SmlPluginInfo returned by sml_plugin_info, and the strings it
 *     points to, must stay valid for the life of the process (use static
 *     storage).
 *   - Host functions never throw. They report failures through SmlStatus;
 *     an internal error is reported as SML_FAILED.
 *
 * Compatibility:
 *   SmlHost only grows; fields are never removed or reordered. Each field
 *   newer than API 1 is marked with the API version that added it. Check
 *   SML_HOST_HAS(host, field) before using any field newer than the oldest
 *   loader API version your plugin supports. ui_overlay_visible was added
 *   after API 2 had shipped: always check it. A plugin declaring a newer
 *   API version than the loader provides is not loaded.
 */
#ifndef SML_PLUGIN_API_H
#define SML_PLUGIN_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define SML_EXTERN_C extern "C"
#else
#define SML_EXTERN_C
#endif

#define SML_EXPORT SML_EXTERN_C __declspec(dllexport)

#define SML_API_VERSION 3u

/* Dear ImGui version number the loader's overlay is built with
 * (IMGUI_VERSION_NUM from imgui.h). Plugins that draw a panel must compile
 * the same ImGui version and pass this value to ui_register_panel. */
#define SML_IMGUI_VERSION 19300u

/* Fills an SmlUiLayout from the ImGui headers the plugin compiles. Only
 * usable where imgui.h is included. */
#define SML_UI_LAYOUT_INIT                                                                         \
    {(uint32_t)sizeof(SmlUiLayout), (uint32_t)IMGUI_VERSION_NUM,  (uint32_t)sizeof(ImGuiIO),       \
     (uint32_t)sizeof(ImGuiStyle),  (uint32_t)sizeof(ImDrawVert), (uint32_t)sizeof(ImDrawIdx),     \
     (uint32_t)sizeof(ImWchar),     (uint32_t)sizeof(ImDrawCmd)}

/* Declared outside the extern "C" block so C++ plugins can hand their own
 * functions to the loader without a cast. A C plugin is unaffected. */
typedef struct SmlHost SmlHost;

/* Overlay callbacks. A panel draw function runs on the game's render thread
 * inside the loader's ImGui frame; it must only draw and return quickly. A
 * task function runs on the game's window thread (see run_on_game_thread). */
typedef void (*SmlUiPanelDrawFn)(const SmlHost* host, void* user);
typedef void (*SmlUiTaskFn)(const SmlHost* host, void* user);

/* Allocator signatures matching ImGuiMemAllocFunc / ImGuiMemFreeFunc. */
typedef void* (*SmlUiAllocFn)(size_t size, void* user);
typedef void (*SmlUiFreeFn)(void* pointer, void* user);

#ifdef __cplusplus
extern "C" {
#endif

/* The ABI structs use the MSVC x64 default packing whatever the plugin's
 * /Zp or #pragma pack setting is. */
#pragma pack(push, 8)

typedef enum SmlLogLevel {
    SML_LOG_TRACE = 0,
    SML_LOG_DEBUG = 1,
    SML_LOG_INFO = 2,
    SML_LOG_WARN = 3,
    SML_LOG_ERROR = 4
} SmlLogLevel;

typedef enum SmlStatus {
    SML_OK = 0,
    SML_INVALID_ARGUMENT = 1,
    SML_NOT_INITIALIZED = 2,
    SML_ALREADY_HOOKED = 3,
    SML_NOT_FOUND = 4,
    SML_NOT_EXECUTABLE = 5,
    SML_UNSUPPORTED = 6,
    SML_MEMORY_ERROR = 7,
    SML_FAILED = 8,
    SML_BUFFER_TOO_SMALL = 9,
    SML_RESERVED_TARGET = 10 /* API 3: the loader owns this hook target */
} SmlStatus;

typedef enum SmlEvent {
    SML_EVENT_GAME_READY = 1,
    SML_EVENT_SHUTDOWN = 2
} SmlEvent;

typedef uint64_t SmlHookId;

typedef struct SmlVersion {
    uint16_t major;
    uint16_t minor;
    uint16_t build;
    uint16_t revision;
} SmlVersion;

typedef struct SmlPluginInfo {
    uint32_t api_version;    /* set to SML_API_VERSION */
    const char* name;        /* UTF-8, shown in the log */
    const char* version;     /* free-form, e.g. "1.2.0" */
    const char* author;      /* may be NULL */
    const char* description; /* may be NULL */
} SmlPluginInfo;

typedef struct SmlModuleInfo {
    uintptr_t base;
    size_t size;
} SmlModuleInfo;

/* Sizes of the ImGui types shared between the loader and a panel plugin;
 * fill it with SML_UI_LAYOUT_INIT. A mismatch means the plugin compiled
 * ImGui with a different imconfig.h and would corrupt the shared context. */
typedef struct SmlUiLayout {
    uint32_t size;           /* sizeof(SmlUiLayout) */
    uint32_t imgui_version;  /* IMGUI_VERSION_NUM */
    uint32_t io_size;        /* sizeof(ImGuiIO) */
    uint32_t style_size;     /* sizeof(ImGuiStyle) */
    uint32_t draw_vert_size; /* sizeof(ImDrawVert) */
    uint32_t draw_idx_size;  /* sizeof(ImDrawIdx) */
    uint32_t wchar_size;     /* sizeof(ImWchar) */
    uint32_t draw_cmd_size;  /* sizeof(ImDrawCmd) */
} SmlUiLayout;

/*
 * Services the loader provides to a plugin. Each plugin receives its own
 * table; pass it back as the first argument of every call. Strings are
 * UTF-8. Module names are DLL names such as "user32.dll"; NULL means the
 * game executable. Patterns are hex bytes with ?? wildcards, e.g.
 * "48 8B 05 ?? ?? ?? ?? E8", and are searched in executable sections only.
 */
struct SmlHost {
    uint32_t size;        /* sizeof(SmlHost) as built into the loader */
    uint32_t api_version; /* SML_API_VERSION of the loader */
    SmlVersion loader_version;
    SmlVersion game_version; /* from ShadowOfWar.exe's version resource */

    /* printf-style logging into mods/loader.log, tagged with the plugin name. */
    void (*log)(const SmlHost* host, SmlLogLevel level, const char* format, ...);

    /* Inline hooks. Hooks are created disabled. *original receives a
     * callable pointer to the unhooked function. A plugin can only change
     * its own hooks; all of them are disabled if the plugin is disabled
     * after a fault, and removed if it is unloaded. SML_ALREADY_HOOKED if
     * the target is hooked already, SML_RESERVED_TARGET for a target the
     * loader owns (see "Hooks" above). */
    SmlStatus (*hook_create)(const SmlHost* host, void* target, void* detour, void** original,
                             SmlHookId* out_id);
    SmlStatus (*hook_enable)(const SmlHost* host, SmlHookId id);
    SmlStatus (*hook_disable)(const SmlHost* host, SmlHookId id);
    SmlStatus (*hook_remove)(const SmlHost* host, SmlHookId id);

    /* Address range of a loaded module. SML_NOT_FOUND if not loaded. */
    SmlStatus (*module_info)(const SmlHost* host, const char* module, SmlModuleInfo* out);

    /* First match of a byte pattern. SML_NOT_FOUND if there is none,
     * SML_INVALID_ARGUMENT if the pattern text is malformed. */
    SmlStatus (*pattern_find)(const SmlHost* host, const char* module, const char* pattern,
                              uintptr_t* out_address);

    /* All matches. Writes up to `capacity` addresses and sets *out_count to
     * the total number of matches; SML_BUFFER_TOO_SMALL if they did not fit. */
    SmlStatus (*pattern_find_all)(const SmlHost* host, const char* module, const char* pattern,
                                  uintptr_t* out_addresses, size_t capacity, size_t* out_count);

    /* True once every plugin has received SML_EVENT_GAME_READY. */
    bool (*is_game_ready)(const SmlHost* host);

    /* The plugin's data directory, mods/<PluginName>/ (created on demand).
     * *out_length receives the length without the terminator. */
    SmlStatus (*plugin_dir)(const SmlHost* host, char* buffer, size_t capacity,
                            size_t* out_length);

    /* Settings stored in mods/<PluginName>/<PluginName>.ini.
     * config_get returns SML_NOT_FOUND for a missing key.
     * config_set writes the file immediately. */
    SmlStatus (*config_get)(const SmlHost* host, const char* section, const char* key,
                            char* buffer, size_t capacity, size_t* out_length);
    SmlStatus (*config_set)(const SmlHost* host, const char* section, const char* key,
                            const char* value);

    /* API 2. Adds an overlay panel. `title` is the window title (UTF-8,
     * copied) and must not be empty. `imgui_version` must equal
     * SML_IMGUI_VERSION; a different version is refused with
     * SML_UNSUPPORTED and logged. Only the version is checked: prefer
     * ui_register_panel_ex, which also checks the ImGui type layout. The
     * panel is drawn after the game's frame is complete. SML_OK is returned
     * even when the overlay is disabled in loader.ini; the panel is then
     * simply never drawn. The loader keeps the panel until the process exits
     * or the plugin is disabled. A panel that crashes or throws is disabled
     * like any other plugin entry point. */
    SmlStatus (*ui_register_panel)(const SmlHost* host, const char* title, uint32_t imgui_version,
                                   SmlUiPanelDrawFn draw, void* user);

    /* API 2. The loader's ImGui context and allocator functions. Call once
     * from the panel callback (or later) and pass them to
     * ImGui::SetCurrentContext and ImGui::SetAllocatorFunctions.
     * SML_NOT_INITIALIZED before the overlay has drawn its first frame,
     * SML_UNSUPPORTED when the overlay is disabled. */
    SmlStatus (*ui_imgui_context)(const SmlHost* host, void** context, SmlUiAllocFn* alloc,
                                  SmlUiFreeFn* free_fn, void** user);

    /* API 2. Queues `fn` to run on the game's main thread, which owns the
     * game window and runs the game loop. It runs from the game's top-level
     * message loop, between two frames, never from a nested message loop
     * the game runs while it waits inside its own code. Works whether or not
     * the overlay is enabled.
     *   SML_OK               queued; `fn` will be called once, unless the
     *                        plugin is disabled first.
     *   SML_NOT_INITIALIZED  the game window does not exist yet.
     *   SML_FAILED           queue full, window gone or shutdown started.
     * On any status other than SML_OK `fn` is never called: free `user`
     * yourself. If `fn` crashes or throws, the plugin is disabled and its
     * other queued tasks are dropped without being called. */
    SmlStatus (*run_on_game_thread)(const SmlHost* host, SmlUiTaskFn fn, void* user);

    /* Added after API 2 shipped: always check SML_HOST_HAS first.
     * True while the overlay menu is open and drawing. The loader then
     * swallows the game's keyboard and mouse messages, but GetAsyncKeyState,
     * raw input and XInput still see the keys, so a plugin polling input
     * directly must check this. Callable from any thread. */
    bool (*ui_overlay_visible)(const SmlHost* host);

    /* API 3. The game's main window (an HWND), or NULL before it exists.
     * Callable from any thread. */
    void* (*game_window)(const SmlHost* host);

    /* API 3. Like ui_register_panel, but also checks that the plugin's
     * ImGui types have the loader's layout. Pass a layout filled with
     * SML_UI_LAYOUT_INIT. */
    SmlStatus (*ui_register_panel_ex)(const SmlHost* host, const char* title,
                                      const SmlUiLayout* layout, SmlUiPanelDrawFn draw, void* user);
};

/* True if the loader's SmlHost contains `field`. */
#define SML_HOST_HAS(host, field)                                                                  \
    ((host)->size >= offsetof(SmlHost, field) + sizeof(((const SmlHost*)0)->field))

/* Resolves a RIP-relative operand, e.g. for `48 8B 05 <rel32>` at `address`
 * use sml_rip_target(address, 3, 7): the operand starts 3 bytes in and the
 * instruction is 7 bytes long. */
static inline uintptr_t sml_rip_target(uintptr_t address, size_t operand_offset,
                                       size_t instruction_length) {
    const int32_t rel = *(const int32_t*)(address + operand_offset);
    return address + instruction_length + (intptr_t)rel;
}

typedef const SmlPluginInfo* (*SmlPluginInfoFn)(void);
typedef bool (*SmlPluginLoadFn)(const SmlHost* host);
typedef void (*SmlPluginEventFn)(SmlEvent event);

#pragma pack(pop)

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SML_PLUGIN_API_H */
