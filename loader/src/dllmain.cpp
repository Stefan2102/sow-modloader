#include <windows.h>

#include "loader.h"

// Kept minimal: no DLL is loaded here. Proxied exports resolve themselves on
// first use, and the loader does its work on its own thread.
//
// DLL_PROCESS_DETACH does nothing. At process exit other threads have been
// killed, possibly while holding a lock, so nothing may lock there; log lines
// are already in the file when they are written.
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        sml::loader::start();
    }
    return TRUE;
}
