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
 * A plugin is a DLL in its own folder, <game>/x64/mods/Name/Name.dll, next
 * to its settings and other files (a single mods/Name.dll also works). It
 * exports:
 *
 *   SML_EXPORT const SmlPluginInfo* sml_plugin_info(void);      required
 *   SML_EXPORT bool sml_plugin_load(const SmlHost* host);        required
 *   SML_EXPORT void sml_plugin_event(SmlEvent event);            optional
 *
 * Lifecycle:
 *   1. sml_plugin_info is called to check the API version.
 *   2. sml_plugin_load runs early, before the game's code is unpacked in
 *      memory. Only hook system DLL functions here.
 *   3. SML_EVENT_GAME_READY is sent once, when both the loader has finished
 *      starting and the game has created its first window. Game code is
 *      readable from here on: scan for patterns and install game hooks.
 *      Normally it is sent on the game's thread before window creation
 *      returns to the game; if the window appeared while plugins were still
 *      loading, it is sent from the loader's thread right after.
 *   4. SML_EVENT_SHUTDOWN is sent when the game calls ExitProcess, while all
 *      modules are still loaded. It is best-effort: it is not sent when the
 *      game crashes or is terminated, it runs on a loader thread, and
 *      plugins share a time limit ([General] ShutdownTimeoutMs in
 *      loader.ini, 2000 ms by default). If a plugin has not returned by
 *      then, the game exits anyway and later plugins are not notified.
 *
 * Unloading:
 *   - A plugin rejected before sml_plugin_load runs (missing exports,
 *     sml_plugin_info returning NULL, unsupported API version) is unloaded.
 *   - If sml_plugin_load returns false, the plugin must first stop any
 *     threads and release anything else it started. The loader removes its
 *     hooks and then unloads it.
 *   - A plugin that crashes in one of its entry points is disabled: its
 *     hooks are removed, but the DLL stays loaded. A C++ exception escaping
 *     an entry point counts as a crash.
 *   - Plugins are otherwise never unloaded while the game runs.
 *
 * Strings and memory:
 *   - The SmlPluginInfo returned by sml_plugin_info, and the strings it
 *     points to, must stay valid for the life of the process (use static
 *     storage).
 *   - Host functions never throw. They report failures through SmlStatus;
 *     an internal error is reported as SML_FAILED.
 *
 * Compatibility:
 *   SmlHost only grows; fields are never removed or reordered. Check
 *   SML_HOST_HAS(host, field) before using fields newer than the
 *   SML_API_VERSION your plugin declares. A plugin declaring a newer API
 *   version than the loader provides is not loaded.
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

#define SML_API_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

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
    SML_BUFFER_TOO_SMALL = 9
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

typedef struct SmlHost SmlHost;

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
     * its own hooks; all of them are removed if the plugin is disabled. */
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

    /* True once SML_EVENT_GAME_READY has been sent. */
    bool (*is_game_ready)(const SmlHost* host);

    /* The plugin's data directory, mods/<PluginName>/ (created on demand).
     * *out_length receives the length without the terminator. */
    SmlStatus (*plugin_dir)(const SmlHost* host, char* buffer, size_t capacity,
                            size_t* out_length);

    /* Settings stored in mods/<PluginName>/settings.ini.
     * config_get returns SML_NOT_FOUND for a missing key.
     * config_set writes the file immediately. */
    SmlStatus (*config_get)(const SmlHost* host, const char* section, const char* key,
                            char* buffer, size_t capacity, size_t* out_length);
    SmlStatus (*config_set)(const SmlHost* host, const char* section, const char* key,
                            const char* value);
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

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SML_PLUGIN_API_H */
