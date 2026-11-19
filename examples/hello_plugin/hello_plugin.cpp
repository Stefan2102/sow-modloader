// Example plugin showing the main parts of the plugin API:
//  - plugin information and API version
//  - logging
//  - per-plugin settings (mods/hello_plugin/hello_plugin.ini)
//  - hooking a system function during load
//  - waiting for SML_EVENT_GAME_READY before touching the game
//
// It appends a configurable suffix to the game window title and logs
// every message box the game shows.

#include <sml/plugin_api.h>

#include <windows.h>

#include <string>

namespace {

const SmlHost* g_host = nullptr;

using MessageBoxWFn = int(WINAPI*)(HWND, LPCWSTR, LPCWSTR, UINT);
MessageBoxWFn g_message_box_w = nullptr;

std::string narrow(LPCWSTR text) {
    if (text == nullptr) {
        return {};
    }
    const int len = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) {
        return {};
    }
    // len includes the terminator; convert into a full-size buffer, then trim it.
    std::string out(static_cast<std::size_t>(len), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), len, nullptr, nullptr) == 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(len - 1));
    return out;
}

std::wstring widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (len <= 1) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(len), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), len) == 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(len - 1));
    return out;
}

int WINAPI message_box_w_detour(HWND owner, LPCWSTR text, LPCWSTR caption, UINT type) {
    g_host->log(g_host, SML_LOG_INFO, "Message box '%s': %s", narrow(caption).c_str(),
                narrow(text).c_str());
    return g_message_box_w(owner, text, caption, type);
}

// Reads a setting, writing the default to hello_plugin.ini the first time so
// users can find and edit it.
std::string setting(const char* key, const char* fallback) {
    char buffer[256];
    size_t length = 0;
    const SmlStatus status =
        g_host->config_get(g_host, "Settings", key, buffer, sizeof(buffer), &length);
    if (status == SML_OK) {
        return std::string(buffer, length);
    }
    if (status == SML_NOT_FOUND) {
        g_host->config_set(g_host, "Settings", key, fallback);
    }
    return fallback;
}

BOOL CALLBACK find_top_level_window(HWND window, LPARAM result) {
    DWORD process_id = 0;
    GetWindowThreadProcessId(window, &process_id);
    if (process_id == GetCurrentProcessId() && GetParent(window) == nullptr) {
        *reinterpret_cast<HWND*>(result) = window;
        return FALSE;
    }
    return TRUE;
}

void on_game_ready() {
    SmlModuleInfo game{};
    if (g_host->module_info(g_host, nullptr, &game) == SML_OK) {
        g_host->log(g_host, SML_LOG_INFO, "Game image at 0x%llX, %llu bytes",
                    static_cast<unsigned long long>(game.base),
                    static_cast<unsigned long long>(game.size));
    }

    const std::wstring suffix = widen(setting("TitleSuffix", " [modded]"));
    if (suffix.empty()) {
        return;
    }
    HWND window = nullptr;
    EnumWindows(&find_top_level_window, reinterpret_cast<LPARAM>(&window));
    if (window == nullptr) {
        g_host->log(g_host, SML_LOG_WARN, "Game window not found");
        return;
    }
    wchar_t title[256] = {};
    GetWindowTextW(window, title, static_cast<int>(std::size(title)));
    const std::wstring new_title = std::wstring(title) + suffix;
    SetWindowTextW(window, new_title.c_str());
    g_host->log(g_host, SML_LOG_INFO, "Window title set to '%s'", narrow(new_title.c_str()).c_str());
}

} // namespace

SML_EXPORT const SmlPluginInfo* sml_plugin_info(void) {
    static const SmlPluginInfo info = {
        SML_API_VERSION,
        "Hello plugin",
        "1.0.0",
        "sow-modloader",
        "Example plugin: window title suffix and message box logging",
    };
    return &info;
}

SML_EXPORT bool sml_plugin_load(const SmlHost* host) {
    g_host = host;
    host->log(host, SML_LOG_INFO, "Running on game %u.%u.%u.%u", host->game_version.major,
              host->game_version.minor, host->game_version.build, host->game_version.revision);

    // System DLL functions can be hooked right away; game code cannot,
    // because it is not unpacked until the game is ready.
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    void* target = user32 != nullptr ? reinterpret_cast<void*>(GetProcAddress(user32, "MessageBoxW"))
                                     : nullptr;
    SmlHookId hook = 0;
    if (target == nullptr ||
        host->hook_create(host, target, reinterpret_cast<void*>(&message_box_w_detour),
                          reinterpret_cast<void**>(&g_message_box_w), &hook) != SML_OK ||
        host->hook_enable(host, hook) != SML_OK) {
        host->log(host, SML_LOG_WARN, "Could not hook MessageBoxW; continuing without it");
    }
    return true;
}

SML_EXPORT void sml_plugin_event(SmlEvent event) {
    switch (event) {
    case SML_EVENT_GAME_READY:
        on_game_ready();
        break;
    case SML_EVENT_SHUTDOWN:
        g_host->log(g_host, SML_LOG_INFO, "Goodbye");
        break;
    }
}
