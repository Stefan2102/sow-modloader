// Plugins that the loader must refuse or disable. One source file, built
// once per variant with a different SML_TEST_VARIANT value.

#include <sml/plugin_api.h>

#include <windows.h>

#include <stdexcept>

#define VARIANT_NO_EXPORTS 1
#define VARIANT_FUTURE_API 2
#define VARIANT_REFUSES 3
#define VARIANT_CRASHES_ON_LOAD 4
#define VARIANT_CRASHES_ON_EVENT 5
#define VARIANT_HANGS_ON_SHUTDOWN 6
#define VARIANT_HOOKS_THEN_REFUSES 7
#define VARIANT_THROWS_ON_EVENT 8
#define VARIANT_CRASHES_IN_DLLMAIN 9
#define VARIANT_PANEL_THEN_REFUSES 10
#define VARIANT_LOGS_FOREVER 11

#if SML_TEST_VARIANT == VARIANT_NO_EXPORTS

// Exports nothing the loader looks for.
SML_EXPORT int unrelated_export(void) {
    return 0;
}

#else

SML_EXPORT const SmlPluginInfo* sml_plugin_info(void) {
#if SML_TEST_VARIANT == VARIANT_FUTURE_API
    static const SmlPluginInfo info = {SML_API_VERSION + 1, "Future API", "1.0", nullptr, nullptr};
#else
    static const SmlPluginInfo info = {SML_API_VERSION, "Broken plugin", "1.0", nullptr, nullptr};
#endif
    return &info;
}

namespace {
volatile int* g_null = nullptr;
}

#if SML_TEST_VARIANT == VARIANT_HOOKS_THEN_REFUSES
namespace {
using ProcessorNumberFn = DWORD(WINAPI*)();
ProcessorNumberFn g_original = nullptr;
DWORD WINAPI detour() {
    return 0xDEAD;
}
} // namespace
#endif

#if SML_TEST_VARIANT == VARIANT_CRASHES_IN_DLLMAIN
BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        *g_null = 1;
    }
    return TRUE;
}
#endif

#if SML_TEST_VARIANT == VARIANT_PANEL_THEN_REFUSES
namespace {
void draw(const SmlHost*, void*) {}
} // namespace
#endif

#if SML_TEST_VARIANT == VARIANT_LOGS_FOREVER
namespace {
const SmlHost* g_host = nullptr;
// Logs as fast as it can, so the process is likely to be killed in the
// middle of a log write when it exits.
DWORD WINAPI log_forever(LPVOID) {
    for (unsigned long long i = 0;; ++i) {
        g_host->log(g_host, SML_LOG_DEBUG, "busy line %llu", i);
    }
}
} // namespace
#endif

SML_EXPORT bool sml_plugin_load(const SmlHost* host) {
    (void)host;
#if SML_TEST_VARIANT == VARIANT_LOGS_FOREVER
    g_host = host;
    return true;
#elif SML_TEST_VARIANT == VARIANT_PANEL_THEN_REFUSES
    // Registers a panel, then gives up: the panel must not stay behind.
    host->ui_register_panel(host, "Refused panel", SML_IMGUI_VERSION, &draw, nullptr);
    return false;
#elif SML_TEST_VARIANT == VARIANT_HOOKS_THEN_REFUSES
    // Hooks a system function, then gives up. The loader must remove the
    // hook before unloading, or later calls would jump into unmapped code.
    void* target = reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentProcessorNumber"));
    SmlHookId id = 0;
    if (host->hook_create(host, target, reinterpret_cast<void*>(&detour),
                          reinterpret_cast<void**>(&g_original), &id) == SML_OK) {
        host->hook_enable(host, id);
    }
    return false;
#elif SML_TEST_VARIANT == VARIANT_REFUSES
    return false;
#elif SML_TEST_VARIANT == VARIANT_CRASHES_ON_LOAD
    *g_null = 1;
    return true;
#else
    return true;
#endif
}

#if SML_TEST_VARIANT == VARIANT_CRASHES_ON_EVENT
SML_EXPORT void sml_plugin_event(SmlEvent event) {
    if (event == SML_EVENT_GAME_READY) {
        *g_null = 1;
    }
}
#endif

#if SML_TEST_VARIANT == VARIANT_THROWS_ON_EVENT
namespace {
__declspec(noinline) void fail_event() {
    throw std::runtime_error("event failure");
}
} // namespace

SML_EXPORT void sml_plugin_event(SmlEvent event) {
    if (event == SML_EVENT_GAME_READY) {
        fail_event();
    }
}
#endif

#if SML_TEST_VARIANT == VARIANT_LOGS_FOREVER
SML_EXPORT void sml_plugin_event(SmlEvent event) {
    if (event == SML_EVENT_GAME_READY) {
        for (int i = 0; i < 4; ++i) {
            if (HANDLE thread = CreateThread(nullptr, 0, &log_forever, nullptr, 0, nullptr)) {
                CloseHandle(thread);
            }
        }
    }
}
#endif

#if SML_TEST_VARIANT == VARIANT_HANGS_ON_SHUTDOWN
// Never returns from the shutdown event; the loader must exit anyway.
SML_EXPORT void sml_plugin_event(SmlEvent event) {
    if (event == SML_EVENT_SHUTDOWN) {
        HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        WaitForSingleObject(never, INFINITE);
    }
}
#endif

#endif
