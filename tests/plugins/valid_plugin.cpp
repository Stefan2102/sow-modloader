// Test plugin that exercises every host service during load and returns
// false if any of them misbehaves, so the loader test only needs to check
// that it ended up loaded.

#include <sml/plugin_api.h>

#include <windows.h>

#include <cstdio>
#include <cstring>

namespace {

const SmlHost* g_host = nullptr;
int g_ready_events = 0;
int g_shutdown_events = 0;

volatile int g_sink = 0;

__declspec(noinline) int hook_target(int value) {
    for (int i = 0; i < value; ++i) {
        g_sink = g_sink + i;
    }
    return value * 2;
}

using HookTargetFn = int (*)(int);
HookTargetFn g_original = nullptr;

int hook_detour(int value) {
    return g_original(value) + 1;
}

int call_target(int value) {
    HookTargetFn volatile fn = &hook_target;
    return fn(value);
}

bool check_hooks(const SmlHost* host) {
    SmlHookId id = 0;
    if (host->hook_create(host, reinterpret_cast<void*>(&hook_target),
                          reinterpret_cast<void*>(&hook_detour),
                          reinterpret_cast<void**>(&g_original), &id) != SML_OK) {
        return false;
    }
    if (call_target(5) != 10) return false;
    if (host->hook_enable(host, id) != SML_OK) return false;
    if (call_target(5) != 11) return false;
    if (host->hook_disable(host, id) != SML_OK) return false;
    if (call_target(5) != 10) return false;
    // Left enabled on purpose: the loader removes it if the plugin fails.
    return host->hook_enable(host, id) == SML_OK;
}

bool check_config(const SmlHost* host) {
    char buffer[64];
    size_t length = 0;
    if (host->config_get(host, "Settings", "Missing", buffer, sizeof(buffer), &length) !=
        SML_NOT_FOUND) {
        return false;
    }
    if (host->config_set(host, "Settings", "Answer", "42") != SML_OK) return false;
    if (host->config_get(host, "settings", "answer", buffer, sizeof(buffer), &length) != SML_OK) {
        return false;
    }
    if (length != 2 || std::strcmp(buffer, "42") != 0) return false;
    char tiny[2];
    return host->config_get(host, "Settings", "Answer", tiny, sizeof(tiny), &length) ==
               SML_BUFFER_TOO_SMALL &&
           length == 2;
}

bool check_queries(const SmlHost* host) {
    if (host->api_version < 1 || !SML_HOST_HAS(host, config_set)) return false;

    SmlModuleInfo kernel{};
    if (host->module_info(host, "kernel32.dll", &kernel) != SML_OK || kernel.base == 0) {
        return false;
    }
    SmlModuleInfo missing{};
    if (host->module_info(host, "no_such_module.dll", &missing) != SML_NOT_FOUND) return false;

    uintptr_t address = 0;
    if (host->pattern_find(host, "kernel32.dll", "not a pattern", &address) !=
        SML_INVALID_ARGUMENT) {
        return false;
    }
    // A sequence of 0xCC padding bytes exists in practically every module.
    size_t count = 0;
    const SmlStatus status =
        host->pattern_find_all(host, "kernel32.dll", "CC CC CC CC", nullptr, 0, &count);
    if (status != SML_BUFFER_TOO_SMALL || count == 0) return false;

    char dir[512];
    size_t length = 0;
    return host->plugin_dir(host, dir, sizeof(dir), &length) == SML_OK && length > 0;
}

void signal_event(const wchar_t* prefix) {
    wchar_t name[64];
    swprintf_s(name, L"%ls%lu", prefix, GetCurrentProcessId());
    if (HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name)) {
        SetEvent(event);
        CloseHandle(event);
    }
}

void on_game_thread(const SmlHost* host, void* /*user*/) {
    DWORD window_thread = 0;
    if (void* window = host->game_window(host)) {
        window_thread = GetWindowThreadProcessId(static_cast<HWND>(window), nullptr);
    }
    host->log(host, SML_LOG_INFO, "task ran on window thread = %d",
              window_thread == GetCurrentThreadId() ? 1 : 0);
    signal_event(L"Local\\sml_test_task_ran_");
}

// The loader owns the window and exit hooks; a plugin is refused.
void check_reserved(const SmlHost* host) {
    void* target =
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "ExitProcess"));
    void* original = nullptr;
    SmlHookId id = 0;
    const SmlStatus status =
        host->hook_create(host, target, reinterpret_cast<void*>(&hook_detour), &original, &id);
    if (status == SML_OK) {
        host->hook_remove(host, id); // no loader in this process
    }
    host->log(host, SML_LOG_INFO, "reserved hook refused = %d",
              status == SML_RESERVED_TARGET ? 1 : 0);
}

} // namespace

SML_EXPORT const SmlPluginInfo* sml_plugin_info(void) {
    static const SmlPluginInfo info = {SML_API_VERSION, "Valid test plugin", "1.0.0", "tests",
                                       "Exercises the host API"};
    return &info;
}

SML_EXPORT bool sml_plugin_load(const SmlHost* host) {
    g_host = host;
    host->log(host, SML_LOG_INFO, "loading, game ready = %d", host->is_game_ready(host) ? 1 : 0);
    return check_queries(host) && check_config(host) && check_hooks(host);
}

SML_EXPORT void sml_plugin_event(SmlEvent event) {
    if (event == SML_EVENT_GAME_READY) {
        ++g_ready_events;
        if (SML_HOST_HAS(g_host, ui_register_panel_ex)) {
            g_host->log(g_host, SML_LOG_INFO, "game window known = %d",
                        g_host->game_window(g_host) != nullptr ? 1 : 0);
            check_reserved(g_host);
            if (g_host->run_on_game_thread(g_host, &on_game_thread, nullptr) != SML_OK) {
                g_host->log(g_host, SML_LOG_INFO, "no game thread");
            }
        }
        // Lets an end-to-end test wait for the event without polling.
        signal_event(L"Local\\sml_test_game_ready_");
    } else if (event == SML_EVENT_SHUTDOWN) {
        ++g_shutdown_events;
    }
    g_host->log(g_host, SML_LOG_INFO, "event %d", static_cast<int>(event));
}

// Queried by the test executable.
SML_EXPORT int test_event_count(SmlEvent event) {
    return event == SML_EVENT_GAME_READY ? g_ready_events : g_shutdown_events;
}

SML_EXPORT int test_call_hooked(int value) {
    return call_target(value);
}
