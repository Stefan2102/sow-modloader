#include "loader.h"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <format>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "code_check.h"
#include "config.h"
#include "hooks.h"
#include "host_api.h"
#include "log.h"
#include "overlay.h"
#include "paths.h"
#include "plugin_manager.h"
#include "ready_gate.h"
#include "text.h"

namespace sml::loader {

namespace {

constexpr std::string_view kGeneral = "General";
constexpr std::string_view kOverlay = "Overlay";

using CreateWindowExWFn = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND,
                                        HMENU, HINSTANCE, LPVOID);
using CreateWindowExAFn = HWND(WINAPI*)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND,
                                        HMENU, HINSTANCE, LPVOID);
using ExitProcessFn = void(WINAPI*)(UINT);

CreateWindowExWFn g_create_window_w = nullptr;
CreateWindowExAFn g_create_window_a = nullptr;
ExitProcessFn g_exit_process = nullptr;

// Written only by the startup thread; read by others only once the gate
// reports startup as finished.
std::unique_ptr<PluginManager> g_plugins;

overlay::Settings g_overlay_settings;

void dispatch_game_ready();
ReadyGate g_gate{&dispatch_game_ready};

std::once_flag g_shutdown_once;

// Code stability check ([General] VerifyCodeStability): fingerprints of the
// game's executable sections at startup and at game-ready, compared again
// at shutdown, to confirm game code was final when plugins were told so.
bool g_verify_code = true;
std::mutex g_code_mutex;
std::optional<code_check::Snapshot> g_code_at_startup;
std::optional<code_check::Snapshot> g_code_at_ready;

// Upper bound for plugins to handle the shutdown event ([General] ShutdownTimeoutMs).
constexpr DWORD kDefaultShutdownTimeoutMs = 2000;
constexpr long long kMaxShutdownTimeoutMs = 60000;
DWORD g_shutdown_timeout_ms = kDefaultShutdownTimeoutMs;

// --- Startup helpers ---------------------------------------------------------

SmlVersion read_file_version(const std::filesystem::path& file) {
    SmlVersion version{};
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(file.c_str(), &handle);
    if (size == 0) {
        return version;
    }
    std::vector<std::byte> data(size);
    VS_FIXEDFILEINFO* info = nullptr;
    UINT info_size = 0;
    if (GetFileVersionInfoW(file.c_str(), 0, size, data.data()) &&
        VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &info_size) &&
        info != nullptr && info_size >= sizeof(VS_FIXEDFILEINFO)) {
        version.major = HIWORD(info->dwFileVersionMS);
        version.minor = LOWORD(info->dwFileVersionMS);
        version.build = HIWORD(info->dwFileVersionLS);
        version.revision = LOWORD(info->dwFileVersionLS);
    }
    return version;
}

std::string to_string(const SmlVersion& v) {
    return std::format("{}.{}.{}.{}", v.major, v.minor, v.build, v.revision);
}

void apply_defaults(Ini& settings, bool& changed) {
    if (!settings.get(kGeneral, "LogLevel")) {
        settings.set(kGeneral, "LogLevel", "info");
        changed = true;
    }
    if (!settings.get(kGeneral, "ShutdownTimeoutMs")) {
        settings.set(kGeneral, "ShutdownTimeoutMs", std::to_string(kDefaultShutdownTimeoutMs));
        changed = true;
    }
    if (!settings.get(kGeneral, "VerifyCodeStability")) {
        settings.set(kGeneral, "VerifyCodeStability", "true");
        changed = true;
    }
    if (!settings.get(kOverlay, "Enabled")) {
        settings.set(kOverlay, "Enabled", "true");
        changed = true;
    }
    if (!settings.get(kOverlay, "ToggleKey")) {
        settings.set(kOverlay, "ToggleKey", "Insert");
        changed = true;
    }
    if (!settings.has_section("Plugins")) {
        settings.ensure_section("Plugins");
        changed = true;
    }
}

// --- Code stability check ----------------------------------------------------

std::optional<code_check::Snapshot> snapshot_game_code() {
    ModuleInfo game;
    if (!query_module(GetModuleHandleW(nullptr), game)) {
        return std::nullopt;
    }
    return code_check::take(game);
}

code_check::Comparison report_code_check(std::string_view stage, std::string_view baseline,
                                         const code_check::Snapshot& before,
                                         const code_check::Snapshot& after) {
    code_check::Comparison result = code_check::compare(before, after);
    log::info("Code check at {} against {} ({:.0f} ms):", stage, baseline, after.milliseconds);
    for (const std::string& line : result.lines) {
        log::info("  {}", line);
    }
    return result;
}

void check_code_at_ready() {
    std::lock_guard lock(g_code_mutex);
    g_code_at_ready = snapshot_game_code();
    if (g_code_at_startup && g_code_at_ready) {
        report_code_check("game-ready", "startup", *g_code_at_startup, *g_code_at_ready);
    }
}

void check_code_at_shutdown() {
    std::lock_guard lock(g_code_mutex);
    if (!g_code_at_ready) {
        return;
    }
    const auto now = snapshot_game_code();
    if (!now) {
        return;
    }
    const auto result = report_code_check("shutdown", "game-ready", *g_code_at_ready, *now);
    switch (result.verdict) {
    case code_check::Verdict::Unchanged:
        if (result.unchecked_bytes == 0) {
            log::info("Game code did not change after game-ready: it was final when plugins "
                      "were told the game is ready");
        } else {
            log::info("Read-only game code ({} bytes) did not change after game-ready; {} bytes "
                      "in writable executable pages could not be checked",
                      result.compared_bytes, result.unchecked_bytes);
        }
        break;
    case code_check::Verdict::Changed:
        log::warn("Game code changed after game-ready: plugins may have seen code that was not "
                  "final yet");
        break;
    case code_check::Verdict::Inconclusive:
        log::info("Game code could not be compared: it lives only in writable pages");
        break;
    }
}

// --- Phase transitions -----------------------------------------------------

// Hook removal is deferred to the game thread: a panel fault happens on the
// render thread, and MinHook must not remove a hook that the game thread may
// be executing.
void deferred_fail_owner(const SmlHost* /*host*/, void* user) {
    std::unique_ptr<std::pair<hooks::Owner, unsigned long>> payload(
        static_cast<std::pair<hooks::Owner, unsigned long>*>(user));
    if (g_plugins) {
        g_plugins->fail_owner(payload->first, payload->second);
    }
}

// Run by ReadyGate exactly once: on the game's thread when its window
// appears after startup, or on the startup thread when the window came first.
void dispatch_game_ready() {
    set_game_ready(true);
    try {
        log::info("Game ready (thread {})", GetCurrentThreadId());
        if (g_verify_code) {
            check_code_at_ready();
        }
        overlay::set_fault_handler([](hooks::Owner owner, unsigned long exception_code) {
            auto payload = std::unique_ptr<std::pair<hooks::Owner, unsigned long>>(
                new (std::nothrow) std::pair<hooks::Owner, unsigned long>(owner,
                                                                         exception_code));
            if (payload && g_plugins &&
                overlay::queue_task(hooks::kLoaderOwner, nullptr, &deferred_fail_owner,
                                    payload.get()) == SML_OK) {
                payload.release();
                return;
            }
            if (g_plugins) {
                g_plugins->fail_owner(owner, exception_code);
            }
        });
        // Install the frame hooks before plugins get their game-ready event:
        // the game creates its swap chain after the main window exists.
        overlay::initialize(g_overlay_settings);
        if (g_plugins) {
            g_plugins->dispatch(SML_EVENT_GAME_READY);
        }
        log::global().flush();
    } catch (...) {
        // Never let a loader failure escape into the game's window creation.
    }
}

DWORD WINAPI shutdown_worker(LPVOID) {
    g_plugins->dispatch(SML_EVENT_SHUTDOWN);
    return 0;
}

// Plugins are notified on a worker thread so that one that blocks cannot
// keep the game from exiting: after the timeout the exit continues, and
// the remaining threads end with the process.
void notify_shutdown() {
    HANDLE worker = CreateThread(nullptr, 0, &shutdown_worker, nullptr, 0, nullptr);
    if (worker == nullptr) {
        log::warn("Cannot start the shutdown thread; plugins are not notified");
        return;
    }
    if (WaitForSingleObject(worker, g_shutdown_timeout_ms) == WAIT_TIMEOUT) {
        const Plugin* stuck = g_plugins->dispatching();
        log::warn("Plugin '{}' did not finish handling shutdown within {} ms; exiting anyway",
                  stuck != nullptr ? stuck->name : std::string("?"), g_shutdown_timeout_ms);
    }
    CloseHandle(worker);
}

void enter_shutdown(UINT exit_code) {
    std::call_once(g_shutdown_once, [exit_code] {
        try {
            log::info("Game is exiting with code {}", exit_code);
            if (g_verify_code) {
                check_code_at_shutdown();
            }
            // Only notify plugins if startup completed.
            if (g_gate.startup_finished() && g_plugins) {
                notify_shutdown();
            }
            log::info("Shutdown complete");
            log::global().flush();
        } catch (...) {
            // Never let a loader failure stop the game from exiting.
        }
    });
}

// A top-level window created by the game executable's own code marks the
// point where the game is unpacked and initialising.
bool is_game_main_window(HWND parent, DWORD style, void* caller) {
    if (parent != nullptr || (style & WS_CHILD) != 0) {
        return false;
    }
    HMODULE caller_module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(caller), &caller_module);
    return caller_module == GetModuleHandleW(nullptr);
}

HWND WINAPI create_window_ex_w_detour(DWORD ex_style, LPCWSTR class_name, LPCWSTR window_name,
                                      DWORD style, int x, int y, int width, int height,
                                      HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    void* caller = _ReturnAddress();
    HWND window = g_create_window_w(ex_style, class_name, window_name, style, x, y, width, height,
                                    parent, menu, instance, param);
    if (window != nullptr && !g_gate.fired() && is_game_main_window(parent, style, caller)) {
        g_gate.mark_window_seen();
    }
    return window;
}

HWND WINAPI create_window_ex_a_detour(DWORD ex_style, LPCSTR class_name, LPCSTR window_name,
                                      DWORD style, int x, int y, int width, int height,
                                      HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    void* caller = _ReturnAddress();
    HWND window = g_create_window_a(ex_style, class_name, window_name, style, x, y, width, height,
                                    parent, menu, instance, param);
    if (window != nullptr && !g_gate.fired() && is_game_main_window(parent, style, caller)) {
        g_gate.mark_window_seen();
    }
    return window;
}

void WINAPI exit_process_detour(UINT exit_code) {
    enter_shutdown(exit_code);
    g_exit_process(exit_code);
}

bool install_hook(const wchar_t* module_name, const char* function, void* detour, void** original) {
    HMODULE module = GetModuleHandleW(module_name);
    void* target = module != nullptr ? reinterpret_cast<void*>(GetProcAddress(module, function))
                                     : nullptr;
    if (target == nullptr) {
        log::error("Cannot find {} to hook", function);
        return false;
    }
    hooks::HookId id = 0;
    hooks::Status status = hooks::create(hooks::kLoaderOwner, target, detour, original, &id);
    if (status == hooks::Status::Ok) {
        status = hooks::enable(hooks::kLoaderOwner, id);
    }
    if (status != hooks::Status::Ok) {
        log::error("Cannot hook {}: {}", function, hooks::status_text(status));
        return false;
    }
    return true;
}

void run_startup() {
    const std::filesystem::path mods = paths::mods_dir();
    const std::filesystem::path settings_path = mods / L"loader.ini";

    Ini settings;
    const bool had_settings = settings.load(settings_path);
    bool settings_changed = !had_settings;
    apply_defaults(settings, settings_changed);

    log::Logger& logger = log::global();
    const bool log_open = logger.open(mods / L"loader.log");

    const std::string level_text = settings.get_string(kGeneral, "LogLevel", "info");
    log::Level level = log::Level::Info;
    const bool level_valid = log::parse_level(level_text, level);
    logger.set_min_level(level);

    const SmlVersion loader = loader_version();
    const SmlVersion game = read_file_version(paths::module_path(nullptr));
    set_game_version(game);

    log::info("sow-modloader {}.{}.{} starting", loader.major, loader.minor, loader.build);
    log::info("Game executable {} version {}", to_utf8(paths::module_path(nullptr).native()),
              to_string(game));
    if (!log_open) {
        OutputDebugStringW(L"sow-modloader: cannot open mods\\loader.log\n");
    }
    if (!level_valid) {
        log::warn("Unknown LogLevel '{}', using info", level_text);
    }

    g_overlay_settings.enabled = settings.get_bool(kOverlay, "Enabled", true);
    const std::string toggle_key = settings.get_string(kOverlay, "ToggleKey", "Insert");
    unsigned int parsed_key = VK_INSERT;
    if (overlay::parse_key(toggle_key, parsed_key)) {
        g_overlay_settings.toggle_key = parsed_key;
    } else {
        g_overlay_settings.toggle_key = VK_INSERT;
        log::warn("Unknown ToggleKey '{}', using Insert", toggle_key);
    }

    g_verify_code = settings.get_bool(kGeneral, "VerifyCodeStability", true);
    if (g_verify_code) {
        std::lock_guard lock(g_code_mutex);
        g_code_at_startup = snapshot_game_code();
    }

    const long long timeout = settings.get_int(kGeneral, "ShutdownTimeoutMs", -1);
    if (timeout >= 0 && timeout <= kMaxShutdownTimeoutMs) {
        g_shutdown_timeout_ms = static_cast<DWORD>(timeout);
    } else {
        log::warn("ShutdownTimeoutMs must be 0 to {}; using {}", kMaxShutdownTimeoutMs,
                  kDefaultShutdownTimeoutMs);
    }

    const hooks::Status hook_status = hooks::initialize();
    if (hook_status != hooks::Status::Ok) {
        log::error("Hooking engine failed to start: {}; plugins are not loaded",
                   hooks::status_text(hook_status));
        return;
    }

    const bool window_w = install_hook(L"user32.dll", "CreateWindowExW",
                                       reinterpret_cast<void*>(&create_window_ex_w_detour),
                                       reinterpret_cast<void**>(&g_create_window_w));
    const bool window_a = install_hook(L"user32.dll", "CreateWindowExA",
                                       reinterpret_cast<void*>(&create_window_ex_a_detour),
                                       reinterpret_cast<void**>(&g_create_window_a));
    if (!window_w && !window_a) {
        // Without a window hook the game-ready event could never be sent, and
        // plugins would wait for it forever. Refuse to load them instead.
        log::error("No window creation hook could be installed; plugins are not loaded");
        return;
    }
    if (!window_w || !window_a) {
        log::warn("Only one window creation hook is installed; game-ready detection relies on it");
    }
    if (!install_hook(L"kernel32.dll", "ExitProcess", reinterpret_cast<void*>(&exit_process_detour),
                      reinterpret_cast<void**>(&g_exit_process))) {
        log::warn("Plugins will not receive the shutdown event");
    }

    g_plugins = std::make_unique<PluginManager>(mods);
    if (g_plugins->load_all(settings)) {
        settings_changed = true;
    }

    if (settings_changed) {
        if (settings.save(settings_path)) {
            log::info("Wrote {}", to_utf8(settings_path.native()));
        } else {
            log::warn("Cannot write {}", to_utf8(settings_path.native()));
        }
    }
    logger.flush();
}

BOOL CALLBACK find_game_window(HWND window, LPARAM result) {
    DWORD process_id = 0;
    GetWindowThreadProcessId(window, &process_id);
    if (process_id == GetCurrentProcessId() && GetParent(window) == nullptr) {
        *reinterpret_cast<bool*>(result) = true;
        return FALSE;
    }
    return TRUE;
}

void report_startup_failure(const char* what) noexcept {
    try {
        log::error("Loader startup failed: {}", what);
        log::global().flush();
    } catch (...) {
    }
}

DWORD WINAPI startup_thread(LPVOID) {
    // No exception may leave this thread, and startup must always be marked
    // finished so the game-ready event is never held back.
    try {
        run_startup();
    } catch (const std::exception& e) {
        report_startup_failure(e.what());
    } catch (...) {
        report_startup_failure("unknown exception");
    }

    // A window created before the hooks were in place is never seen by the
    // window hook; detect it here instead.
    bool has_window = false;
    EnumWindows(&find_game_window, reinterpret_cast<LPARAM>(&has_window));
    if (has_window && !g_gate.fired()) {
        log::info("Game window already existed when startup finished");
        g_gate.mark_window_seen();
    }
    g_gate.mark_startup_finished();
    return 0;
}

} // namespace

void start() noexcept {
    // Creating a thread is the only work done from DllMain. It is safe here
    // because DllMain never waits for the thread: it starts running once the
    // loader lock is released, and only then loads files and DLLs. There is
    // no later point the loader is guaranteed to get control without hooking
    // the game's entry point. If the thread cannot be created the loader
    // stays inactive and the game runs as usual.
    HANDLE thread = CreateThread(nullptr, 0, &startup_thread, nullptr, 0, nullptr);
    if (thread != nullptr) {
        CloseHandle(thread);
    }
}

void detach() noexcept {
    // Only called when the DLL is unloaded while the process keeps running,
    // e.g. by FreeLibrary in a test. At process exit the shutdown path has
    // already flushed the log.
    log::global().flush();
}

} // namespace sml::loader
