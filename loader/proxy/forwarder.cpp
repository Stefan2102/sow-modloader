// Resolves proxy exports to the system DLL on first use.
//
// Nothing here runs from DllMain. The first call to any export goes through
// a generated resolver thunk, which calls sml_proxy_resolve(index): the
// system DLL is loaded once, the export's table slot is patched to the real
// function, and the call continues there. This is the same model as a
// delay-loaded import. Exports the system DLL lacks are pointed at a
// fallback that sets ERROR_PROC_NOT_FOUND and returns the failure value
// configured in the export list.

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>

namespace {

struct ExportEntry {
    const char* name;
    std::uint64_t failure_value;
};

constexpr ExportEntry kExports[] = {
#include "proxy_exports.inc"
};
constexpr std::size_t kExportCount = std::size(kExports);

INIT_ONCE g_load_once = INIT_ONCE_STATIC_INIT;
HMODULE g_system_dll = nullptr;

BOOL CALLBACK load_system_dll(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t system_dir[MAX_PATH];
    const UINT len = GetSystemDirectoryW(system_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return TRUE;
    }
    std::wstring path(system_dir, len);
    path += L'\\';
    path += SML_PROXY_SYSTEM_DLL;
    g_system_dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return TRUE;
}

} // namespace

// Defined in the generated assembly.
extern "C" void* sml_proxy_table[];
extern "C" void* const sml_proxy_fallback_table[];

// Called by the resolver thunk with the export index; returns the address
// to continue at. Safe to call concurrently: every caller computes the same
// value and slot stores are atomic.
extern "C" void* sml_proxy_resolve(unsigned index) {
    if (index >= kExportCount) {
        // Unreachable with generated code; fail the call rather than crash.
        return sml_proxy_fallback_table[0];
    }
    InitOnceExecuteOnce(&g_load_once, &load_system_dll, nullptr, nullptr);

    void* target = nullptr;
    if (g_system_dll != nullptr) {
        target = reinterpret_cast<void*>(GetProcAddress(g_system_dll, kExports[index].name));
    }
    if (target == nullptr) {
        target = sml_proxy_fallback_table[index];
    }
    InterlockedExchangePointer(&sml_proxy_table[index], target);
    return target;
}

// Tail-called by a fallback thunk in place of a missing export.
extern "C" std::uint64_t sml_proxy_fail(unsigned index) {
    SetLastError(ERROR_PROC_NOT_FOUND);
    return index < kExportCount ? kExports[index].failure_value : 0;
}
