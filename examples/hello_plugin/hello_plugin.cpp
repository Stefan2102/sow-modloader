// Example plugin showing the main parts of the plugin API:
//  - plugin information and API version
//  - logging
//  - per-plugin settings (mods/hello-plugin/hello-plugin.ini)
//  - hooking a system function during load
//  - waiting for SML_EVENT_GAME_READY before touching the game
//  - changing the game window from the game's own thread
//
// It appends a configurable suffix to the game window title and logs
// every message box the game shows.

#include <sml/plugin_api.h>

#include <windows.h>

#include <memory>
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

// Runs on the game's main thread, which owns the window: SetWindowTextW
// from any other thread would wait for that thread to pump messages.
void set_title(const SmlHost* host, void* user) {
    std::unique_ptr<std::wstring> suffix(static_cast<std::wstring*>(user));
    HWND window = static_cast<HWND>(host->game_window(host));
    if (window == nullptr) {
        return;
    }
    wchar_t title[256] = {};
    GetWindowTextW(window, title, static_cast<int>(std::size(title)));
    const std::wstring new_title = std::wstring(title) + *suffix;
    SetWindowTextW(window, new_title.c_str());
    host->log(host, SML_LOG_INFO, "Window title set to '%s'", narrow(new_title.c_str()).c_str());
}

void on_game_ready() {
    SmlModuleInfo game{};
    if (g_host->module_info(g_host, nullptr, &game) == SML_OK) {
        g_host->log(g_host, SML_LOG_INFO, "Game image at 0x%llX, %llu bytes",
                    static_cast<unsigned long long>(game.base),
                    static_cast<unsigned long long>(game.size));
    }

    auto suffix = std::make_unique<std::wstring>(widen(setting("TitleSuffix", " [modded]")));
    if (suffix->empty()) {
        return;
    }
    if (!SML_HOST_HAS(g_host, game_window)) {
        g_host->log(g_host, SML_LOG_WARN, "This loader does not report the game window");
        return;
    }
    // On success the task owns the suffix; otherwise it is freed here.
    if (g_host->run_on_game_thread(g_host, &set_title, suffix.get()) == SML_OK) {
        suffix.release();
    }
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

    // System DLL functions can be hooked right away. Game code is left
    // alone until SML_EVENT_GAME_READY: the engine does not exist yet.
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
