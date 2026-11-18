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

int run_child(const fs::path& proxy) {
    wchar_t name[64];
    swprintf_s(name, L"Local\\sml_test_game_ready_%lu", GetCurrentProcessId());
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, name);
    if (ready == nullptr) {
        return 10;
    }
    if (LoadLibraryW(proxy.c_str()) == nullptr) {
        return 11;
    }
    HWND window = CreateWindowExW(0, L"STATIC", L"sml loader test", WS_OVERLAPPED, 0, 0, 64, 64,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (window == nullptr) {
        return 12;
    }
    // Either the window hook or the startup thread delivers the event.
    if (WaitForSingleObject(ready, 30000) != WAIT_OBJECT_0) {
        return 13;
    }
    DestroyWindow(window);
    ExitProcess(0);
}

struct Scenario {
    const char* name;
    std::vector<fs::path> plugins; // copied into mods/
    std::string loader_ini;        // initial mods/loader.ini, empty = none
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

    std::wstring command = L"\"" + self.native() + L"\" --child \"" + deployed.native() + L"\"";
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
                                                "[valid_plugin] event 1",
                                                "Game is exiting with code 0",
                                                "Code check at shutdown against game-ready",
                                                "Game code did not change after game-ready",
                                                "[valid_plugin] event 2",
                                                "Shutdown complete",
                                            }));
    SML_CHECK(result.log.find("[ERROR]") == std::string::npos);
    SML_CHECK(result.log.find("[WARN ]") == std::string::npos);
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

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--child") {
        return run_child(argv[2]);
    }
    if (argc != 3) {
        std::fwprintf(stderr, L"usage: %ls <proxy dll> <test plugin directory>\n", argv[0]);
        return 2;
    }
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    test_lifecycle(self, argv[1], argv[2]);
    test_shutdown_timeout(self, argv[1], argv[2]);
    return sml::test::finish();
}
