#include <windows.h>

#include "loader.h"

// Kept minimal: no DLL is loaded here. Proxied exports resolve themselves on
// first use, and the loader does its work on its own thread.
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(module);
        sml::loader::start();
        break;
    case DLL_PROCESS_DETACH:
        // reserved is non-null when the process is exiting. Other threads
        // have then been terminated and may have died holding the log's
        // lock, so nothing is done; the ExitProcess hook flushed the log.
        if (reserved == nullptr) {
            sml::loader::detach();
        }
        break;
    default:
        break;
    }
    return TRUE;
}
