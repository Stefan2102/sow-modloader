// Plugins that the loader must refuse or disable. One source file, built
// once per variant with a different SML_TEST_VARIANT value.

#include <sml/plugin_api.h>

#include <windows.h>

#define VARIANT_NO_EXPORTS 1
#define VARIANT_FUTURE_API 2
#define VARIANT_REFUSES 3
#define VARIANT_CRASHES_ON_LOAD 4
#define VARIANT_CRASHES_ON_EVENT 5
#define VARIANT_HANGS_ON_SHUTDOWN 6
#define VARIANT_HOOKS_THEN_REFUSES 7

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

SML_EXPORT bool sml_plugin_load(const SmlHost* host) {
    (void)host;
#if SML_TEST_VARIANT == VARIANT_HOOKS_THEN_REFUSES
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
