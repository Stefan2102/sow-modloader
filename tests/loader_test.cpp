// End-to-end test of the deployed loader DLL.
//
// Parent mode: for each scenario, lays out <temp>/x64/winhttp.dll and
// <temp>/x64/mods/ with test plugins, runs this executable again in child
// mode, then checks the log the loader wrote.
//
// Child mode: loads the proxy DLL like the game would, creates a top-level
// window (the game-ready trigger), waits for the plugin to see the event,
// and exits through ExitProcess so the loader sends the shutdown event.

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <string>
#include <vector>

#include "check.h"

namespace fs = std::filesystem;

namespace {

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

bool contains_in_order(const std::string& text, std::initializer_list<const char*> parts) {
    std::size_t position = 0;
    for (const char* part : parts) {
        position = text.find(part, position);
        if (position == std::string::npos) {
            std::fprintf(stderr, "missing in order: %s\n", part);
            return false;
        }
    }
    return true;
}

HANDLE create_test_event(const wchar_t* prefix) {
    wchar_t name[64];
    swprintf_s(name, L"%ls%lu", prefix, GetCurrentProcessId());
    return CreateEventW(nullptr, TRUE, FALSE, name);
}

// Plays the game: the window is created and the message loop runs from the
// same function, as in ShadowOfWar.exe, so game-thread tasks run from here.
int run_child(const fs::path& proxy, bool window_first) {
    HANDLE ready = create_test_event(L"Local\\sml_test_game_ready_");
    HANDLE task_ran = create_test_event(L"Local\\sml_test_task_ran_");
    if (ready == nullptr || task_ran == nullptr) {
        return 10;
    }
    // Like the game, the window uses a class registered by the executable.
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = &DefWindowProcW;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = L"SmlTestGameWindow";
    if (RegisterClassW(&window_class) == 0) {
        return 14;
    }
    HWND window = nullptr;
    if (window_first) {
        // Both windows exist before the loader starts. Only the one whose
        // class and instance belong to the executable is the game's.
        HWND decoy = CreateWindowExW(0, L"STATIC", L"decoy", WS_OVERLAPPED, 0, 0, 64, 64, nullptr,
                                     nullptr, GetModuleHandleW(L"user32.dll"), nullptr);
        window = CreateWindowExW(0, L"SmlTestGameWindow", L"sml loader test", WS_OVERLAPPED, 0, 0,
                                 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (decoy == nullptr || window == nullptr) {
            return 12;
        }
    }
    if (LoadLibraryW(proxy.c_str()) == nullptr) {
        return 11;
    }
    if (!window_first) {
        // The game creates its window long after the loader has started;
        // wait until the loader is past installing its hooks.
        const fs::path log = proxy.parent_path() / L"mods" / L"loader.log";
        const ULONGLONG deadline = GetTickCount64() + 10000;
        while (read_file(log).find("Overlay: ") == std::string::npos &&
               GetTickCount64() < deadline) {
            Sleep(10);
        }
        window = CreateWindowExW(0, L"SmlTestGameWindow", L"sml loader test", WS_OVERLAPPED, 0, 0,
                                 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (window == nullptr) {
            return 12;
        }
    }
    // Either the window hook or the startup thread delivers the event.
    if (WaitForSingleObject(ready, 30000) != WAIT_OBJECT_0) {
        return 13;
    }
    // The game's top-level message loop, which runs queued plugin tasks.
    const ULONGLONG end = GetTickCount64() + 10000;
    MSG message;
    while (WaitForSingleObject(task_ran, 0) != WAIT_OBJECT_0 && GetTickCount64() < end) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        MsgWaitForMultipleObjects(1, &task_ran, FALSE, 10, QS_ALLINPUT);
    }
    DestroyWindow(window);
    ExitProcess(0);
}

struct Scenario {
    const char* name;
    std::vector<fs::path> plugins; // copied into mods/
    std::string loader_ini;        // initial mods/loader.ini, empty = none
    bool window_first = false;     // the game window exists before the loader starts
};

struct ChildResult {
    DWORD exit_code = 1;
    double seconds = 0;
    std::string log;
    std::string settings;
    fs::path root;
};

ChildResult run_scenario(const fs::path& self, const fs::path& proxy, const Scenario& scenario) {
    ChildResult result;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    result.root = fs::path(temp) / L"sml_loader_test" / scenario.name;
    const fs::path game_dir = result.root / L"x64";
    const fs::path mods = game_dir / L"mods";
    std::error_code ec;
    fs::remove_all(result.root, ec);
    fs::create_directories(mods, ec);

    const fs::path deployed = game_dir / L"winhttp.dll";
    fs::copy_file(proxy, deployed, ec);
    SML_CHECK(!ec);
    for (const fs::path& plugin : scenario.plugins) {
        // Installed the recommended way: mods/<Name>/<Name>.dll.
        const fs::path folder = mods / plugin.stem();
        fs::create_directories(folder, ec);
        fs::copy_file(plugin, folder / plugin.filename(), ec);
        SML_CHECK(!ec);
    }
    if (!scenario.loader_ini.empty()) {
        std::ofstream(mods / L"loader.ini", std::ios::binary) << scenario.loader_ini;
    }

    std::wstring command = L"\"" + self.native() + L"\" " +
                           (scenario.window_first ? L"--child-window-first" : L"--child") + L" \"" +
                           deployed.native() + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    const auto started = std::chrono::steady_clock::now();
    SML_CHECK(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                             nullptr, &startup, &process));
    if (WaitForSingleObject(process.hProcess, 60000) == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, 99);
        WaitForSingleObject(process.hProcess, INFINITE);
    }
    result.seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    GetExitCodeProcess(process.hProcess, &result.exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);

    result.log = read_file(mods / L"loader.log");
    result.settings = read_file(mods / L"loader.ini");
    return result;
}

void finish_scenario(const Scenario& scenario, const ChildResult& result, int failures_before) {
    if (result.exit_code != 0) {
        std::fprintf(stderr, "[%s] child exited with %lu\n", scenario.name, result.exit_code);
    }
    std::error_code ec;
    if (sml::test::failures() != failures_before) {
        std::fprintf(stderr, "--- [%s] loader.log ---\n%s\n", scenario.name, result.log.c_str());
    } else {
        fs::remove_all(result.root, ec);
    }
}

void test_lifecycle(const fs::path& self, const fs::path& proxy, const fs::path& plugin_dir) {
    const int failures_before = sml::test::failures();
    const Scenario scenario{"lifecycle", {plugin_dir / L"valid_plugin.dll"}, ""};
    const ChildResult result = run_scenario(self, proxy, scenario);

    SML_CHECK(result.exit_code == 0);
    SML_CHECK(contains_in_order(result.log, {
                                                "sow-modloader",
                                                "starting",
                                                "Found 1 plugin(s)",
                                                "[valid_plugin] loading, game ready = 0",
                                                "Loaded 'Valid test plugin' 1.0.0 by tests",
                                                "1 of 1 plugin(s) loaded",
                                                "Game ready",
                                                "Code check at game-ready against startup",
                                                "[valid_plugin] game window known = 1",
                                                "[valid_plugin] reserved hook refused = 1",
                                                "[valid_plugin] event 1",
                                                "[valid_plugin] task ran on window thread = 1",
                                                "Game is exiting with code 0",
                                                "Code check at shutdown against game-ready",
                                                "Game code did not change after game-ready",
                                                "[valid_plugin] event 2",
                                                "Shutdown complete",
                                            }));
    SML_CHECK(result.log.find("[ERROR]") == std::string::npos);
    SML_CHECK(result.log.find("Game window 0x") != std::string::npos);
    // The only warning is the refused hook the plugin asked for on purpose.
    SML_CHECK(result.log.find("[WARN ] [loader]") == std::string::npos);
    SML_CHECK(result.log.find("main message loop not identified") == std::string::npos);
    SML_CHECK(result.settings.find("LogLevel = info") != std::string::npos);
    SML_CHECK(result.settings.find("ShutdownTimeoutMs = 2000") != std::string::npos);
    SML_CHECK(result.settings.find("VerifyCodeStability = true") != std::string::npos);
    SML_CHECK(result.settings.find("valid_plugin = true") != std::string::npos);
    finish_scenario(scenario, result, failures_before);
}

void test_shutdown_timeout(const fs::path& self, const fs::path& proxy,
                           const fs::path& plugin_dir) {
    const int failures_before = sml::test::failures();
    const Scenario scenario{"shutdown_timeout",
                            {plugin_dir / L"valid_plugin.dll", plugin_dir / L"hangs_on_shutdown.dll"},
                            "[General]\r\nShutdownTimeoutMs = 500\r\n"};
    const ChildResult result = run_scenario(self, proxy, scenario);

    // The plugin never returns, yet the process exits normally and promptly.
    SML_CHECK(result.exit_code == 0);
    SML_CHECK(result.seconds < 20.0);
    SML_CHECK(contains_in_order(
        result.log, {
                        "2 of 2 plugin(s) loaded",
                        "Game ready",
                        "Game is exiting with code 0",
                        "Plugin 'hangs_on_shutdown' did not finish handling shutdown within 500 ms",
                        "Shutdown complete",
                    }));
    finish_scenario(scenario, result, failures_before);
}

// The game window existed before the loader started: it is found by its
// class and instance, a window of another module is not taken for it, and
// plugins still get game-ready and can run game-thread tasks.
void test_window_first(const fs::path& self, const fs::path& proxy, const fs::path& plugin_dir) {
    const int failures_before = sml::test::failures();
    Scenario scenario{"window_first", {plugin_dir / L"valid_plugin.dll"}, ""};
    scenario.window_first = true;
    const ChildResult result = run_scenario(self, proxy, scenario);

    SML_CHECK(result.exit_code == 0);
    SML_CHECK(contains_in_order(result.log, {
                                                "1 of 1 plugin(s) loaded",
                                                "Game window already existed when startup finished",
                                                "main message loop not identified",
                                                "Game ready",
                                                "[valid_plugin] game window known = 1",
                                                "[valid_plugin] event 1",
                                                "[valid_plugin] task ran on window thread = 1",
                                                "Shutdown complete",
                                            }));
    finish_scenario(scenario, result, failures_before);
}

// Threads that log non-stop are killed at exit in the middle of a write.
// The process must still exit promptly: nothing may wait for a lock they
// held.
void test_exit_while_logging(const fs::path& self, const fs::path& proxy,
                             const fs::path& plugin_dir) {
    const int failures_before = sml::test::failures();
    const Scenario scenario{"exit_while_logging",
                            {plugin_dir / L"valid_plugin.dll", plugin_dir / L"logs_forever.dll"},
                            "[General]\r\nLogLevel = debug\r\n"};
    const ChildResult result = run_scenario(self, proxy, scenario);

    SML_CHECK(result.exit_code == 0);
    SML_CHECK(result.seconds < 20.0);
    SML_CHECK(result.log.find("busy line") != std::string::npos);
    SML_CHECK(result.log.find("Shutdown complete") != std::string::npos);
    finish_scenario(scenario, result, failures_before);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--child") {
        return run_child(argv[2], false);
    }
    if (argc == 3 && std::wstring_view(argv[1]) == L"--child-window-first") {
        return run_child(argv[2], true);
    }
    if (argc != 3) {
        std::fwprintf(stderr, L"usage: %ls <proxy dll> <test plugin directory>\n", argv[0]);
        return 2;
    }
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    test_lifecycle(self, argv[1], argv[2]);
    test_shutdown_timeout(self, argv[1], argv[2]);
    test_window_first(self, argv[1], argv[2]);
    test_exit_while_logging(self, argv[1], argv[2]);
    return sml::test::finish();
}
