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

/// --- Code stability check ----------------------------------------------------

std::optional<code_check::Snapshot> snapshot_game_code() {
    ModuleInfo game;
    if (!query_module(GetModuleHandleW(nullptr), game)) {
        return std::nullopt;
    }
    return code_check::take(game);
}

// Hook patches are expected changes; leave them out of every comparison.
std::vector<code_check::Range> hook_patches() {
    std::vector<code_check::Range> ranges;
    for (const hooks::PatchRange& patch : hooks::patched_ranges()) {
        ranges.push_back({patch.begin, patch.size});
    }
    return ranges;
}

code_check::Comparison report_code_check(std::string_view stage, std::string_view baseline,
                                         const code_check::Snapshot& before,
                                         const code_check::Snapshot& after) {
    const std::vector<code_check::Range> masked = hook_patches();
    code_check::Comparison result = code_check::compare(before, after, masked);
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
            log::info("Game code did not change after game-ready, apart from hook patches");
        } else {
            log::info("Read-only game code ({} bytes) did not change after game-ready, apart "
                      "from hook patches; {} bytes in writable executable pages could not be "
                      "checked",
                      result.compared_bytes, result.unchecked_bytes);
        }
        break;
    case code_check::Verdict::Changed:
        log::warn("Game code changed after game-ready outside any hook: something patched the "
                  "game without the loader");
        break;
    case code_check::Verdict::Inconclusive:
        log::info("Game code could not be compared: it lives only in writable pages");
        break;
    }
}

// --- Phase transitions -----------------------------------------------------

// Run by ReadyGate exactly once: on the game's thread when its window
// appears after startup, or on the startup thread when the window came first.
void dispatch_game_ready() {
    try {
        log::info("Game ready (thread {})", GetCurrentThreadId());
        if (g_verify_code) {
            check_code_at_ready();
        }
        // A panel or task fault is handled on the thread that saw it: the
        // plugin is disabled and its hooks are disabled right away.
        overlay::set_fault_handler([](hooks::Owner owner, const std::string& what) {
            if (g_plugins) {
                g_plugins->fail_owner(owner, what);
            }
        });
        if (g_plugins) {
            g_plugins->dispatch(SML_EVENT_GAME_READY);
        }
    } catch (...) {
        // Never let a loader failure escape into the game's window creation.
    }
    // Only now has every plugin seen the event (SmlHost::is_game_ready).
    set_game_ready(true);
}

DWORD WINAPI shutdown_worker(LPVOID) {
    // Waits for a game-ready dispatch still running on another thread
    // (PluginManager::dispatch never overlaps), within the caller's timeout.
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
            overlay::begin_shutdown();
            log::info("Game is exiting with code {}", exit_code);
            if (g_verify_code) {
                check_code_at_shutdown();
            }
            // Only notify plugins if startup completed.
            if (g_gate.startup_finished() && g_plugins) {
                notify_shutdown();
            }
            log::info("Shutdown complete");
        } catch (...) {
            // Never let a loader failure stop the game from exiting.
        }
    });
}

// A top-level window created by the game executable's own code is the
// game's main window (ShadowOfWar.exe creates exactly one, from its main
// thread, in the function that then runs its message loop).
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

std::atomic<bool> g_game_window_seen{false};

// `slot` is the stack address holding the return address into the game's
// window-creating function; see overlay::attach_game_window.
void on_game_window(HWND window, void* slot) {
    if (g_game_window_seen.exchange(true)) {
        return;
    }
    overlay::attach_game_window(window, reinterpret_cast<std::uintptr_t>(slot));
    g_gate.mark_window_seen();
}

HWND WINAPI create_window_ex_w_detour(DWORD ex_style, LPCWSTR class_name, LPCWSTR window_name,
                                      DWORD style, int x, int y, int width, int height,
                                      HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    void* caller = _ReturnAddress();
    void* slot = _AddressOfReturnAddress();
    HWND window = g_create_window_w(ex_style, class_name, window_name, style, x, y, width, height,
                                    parent, menu, instance, param);
    if (window != nullptr && !g_game_window_seen.load() &&
        is_game_main_window(parent, style, caller)) {
        on_game_window(window, slot);
    }
    return window;
}

HWND WINAPI create_window_ex_a_detour(DWORD ex_style, LPCSTR class_name, LPCSTR window_name,
                                      DWORD style, int x, int y, int width, int height,
                                      HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    void* caller = _ReturnAddress();
    void* slot = _AddressOfReturnAddress();
    HWND window = g_create_window_a(ex_style, class_name, window_name, style, x, y, width, height,
                                    parent, menu, instance, param);
    if (window != nullptr && !g_game_window_seen.load() &&
        is_game_main_window(parent, style, caller)) {
        on_game_window(window, slot);
    }
    return window;
}

void WINAPI exit_process_detour(UINT exit_code) {
    enter_shutdown(exit_code);
    g_exit_process(exit_code);
}

void* find_export(const wchar_t* module_name, const char* function) {
    HMODULE module = GetModuleHandleW(module_name);
    return module != nullptr ? reinterpret_cast<void*>(GetProcAddress(module, function)) : nullptr;
}

bool install_hook(const wchar_t* module_name, const char* function, void* detour, void** original) {
    void* target = find_export(module_name, function);
    if (target == nullptr) {
        log::error("Cannot find {} to hook", function);
        return false;
    }
    hooks::reserve(target);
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

// Installs the window and exit hooks. Done first, so the game's window is
// seen by the hook rather than found after the fact. Returns false if no
// window hook could be installed.
bool install_lifecycle_hooks() {
    const hooks::Status hook_status = hooks::initialize();
    if (hook_status != hooks::Status::Ok) {
        log::error("Hooking engine failed to start: {}; plugins are not loaded",
                   hooks::status_text(hook_status));
        return false;
    }
    // What the reserved functions lead to; plugins may not hook these either.
    hooks::reserve(find_export(L"ntdll.dll", "RtlExitUserProcess"));
    hooks::reserve(find_export(L"win32u.dll", "NtUserCreateWindowEx"));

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
        return false;
    }
    if (!window_w || !window_a) {
        log::warn("Only one window creation hook is installed; game-ready detection relies on it");
    }
    if (!install_hook(L"kernel32.dll", "ExitProcess", reinterpret_cast<void*>(&exit_process_detour),
                      reinterpret_cast<void**>(&g_exit_process))) {
        log::warn("Plugins will not receive the shutdown event");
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

    if (!install_lifecycle_hooks()) {
        return;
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

    // Creating the throwaway Direct3D device that locates the swap chain
    // methods takes several hundred milliseconds; it happens here, on the
    // loader's thread, and never stalls the game's main thread.
    overlay::initialize(g_overlay_settings);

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
}

// The game's main window if it already exists: a top-level window of this
// process whose instance and window class both belong to the game
// executable. Windows of other modules (IME, overlays, plugins, the loader's
// own Direct3D probe) never match.
BOOL CALLBACK find_game_window(HWND window, LPARAM result) {
    DWORD process_id = 0;
    GetWindowThreadProcessId(window, &process_id);
    if (process_id != GetCurrentProcessId() || GetParent(window) != nullptr ||
        (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD) != 0) {
        return TRUE;
    }
    const auto exe = reinterpret_cast<LONG_PTR>(GetModuleHandleW(nullptr));
    if (GetWindowLongPtrW(window, GWLP_HINSTANCE) != exe ||
        static_cast<LONG_PTR>(GetClassLongPtrW(window, GCLP_HMODULE)) != exe) {
        return TRUE;
    }
    *reinterpret_cast<HWND*>(result) = window;
    return FALSE;
}

void report_startup_failure(const char* what) noexcept {
    try {
        log::error("Loader startup failed: {}", what);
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
    // window hook; look for it here instead.
    if (!g_game_window_seen.load()) {
        HWND window = nullptr;
        EnumWindows(&find_game_window, reinterpret_cast<LPARAM>(&window));
        if (window != nullptr) {
            log::info("Game window already existed when startup finished");
            on_game_window(window, nullptr);
        }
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

} // namespace sml::loader
