// Checks the overlay's settings parser, its refusal of panels built against
// another Dear ImGui version or layout, and the game-thread task bridge:
// tasks run only from the top-level message loop, faults disable just the
// faulting owner, and the bridge refuses work once the window is gone or
// shutdown has begun. The Direct3D path is not touched.

#include "check.h"
#include "log.h"
#include "overlay.h"

#include <sml/plugin_api.h>

#include <imgui.h>

#include <windows.h>
#include <intrin.h>

#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void draw(const SmlHost* /*host*/, void* /*user*/) {}

struct Recorded {
    sml::hooks::Owner owner;
    std::string what;
};
std::vector<Recorded> g_faults;

int g_ran_a = 0;
int g_ran_after_crash = 0;
int g_ran_other = 0;
int g_ran_removed = 0;
volatile int* g_null = nullptr;

void count(const SmlHost* /*host*/, void* user) {
    ++*static_cast<int*>(user);
}

void crash(const SmlHost* /*host*/, void* /*user*/) {
    *g_null = 1;
}

void throw_cpp(const SmlHost* /*host*/, void* /*user*/) {
    throw std::runtime_error("task failure");
}

#pragma warning(push)
#pragma warning(disable : 4717) // recursive on all paths: that is the point
__declspec(noinline) int recurse(volatile int depth) {
    volatile char pad[4096];
    pad[0] = static_cast<char>(depth);
    return recurse(depth + 1) + pad[0];
}
#pragma warning(pop)

void overflow(const SmlHost* /*host*/, void* /*user*/) {
    recurse(0);
}

bool faulted(sml::hooks::Owner owner, const char* text) {
    for (const Recorded& fault : g_faults) {
        if (fault.owner == owner && fault.what.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// Pumps from a different function than the one that created the window:
// the bridge must treat this as a nested message loop and leave tasks alone.
__declspec(noinline) void nested_pump(DWORD milliseconds) {
    const ULONGLONG end = GetTickCount64() + milliseconds;
    MSG message;
    while (GetTickCount64() < end) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(1);
    }
}

void check_parse_key() {
    unsigned int key = 0;
    SML_CHECK(sml::overlay::parse_key("Insert", key) && key == VK_INSERT);
    SML_CHECK(sml::overlay::parse_key("delete", key) && key == VK_DELETE);
    SML_CHECK(sml::overlay::parse_key("F10", key) && key == VK_F10);
    SML_CHECK(sml::overlay::parse_key("f24", key) && key == VK_F24);
    SML_CHECK(sml::overlay::parse_key("A", key) && key == 'A');
    SML_CHECK(sml::overlay::parse_key("a", key) && key == 'A');
    SML_CHECK(sml::overlay::parse_key("0x2D", key) && key == VK_INSERT);
    SML_CHECK(!sml::overlay::parse_key("", key));
    SML_CHECK(!sml::overlay::parse_key("F25", key));
    SML_CHECK(!sml::overlay::parse_key("not-a-key", key));
}

void check_panels(const SmlHost& host) {
    SML_CHECK(sml::overlay::add_panel(1, "overlay_test", &host, "Test panel", SML_IMGUI_VERSION,
                                      nullptr, &draw, nullptr) == SML_OK);
    SML_CHECK(sml::overlay::add_panel(2, "overlay_test", &host, "Wrong ImGui",
                                      SML_IMGUI_VERSION - 1, nullptr, &draw,
                                      nullptr) == SML_UNSUPPORTED);

    const SmlUiLayout layout = SML_UI_LAYOUT_INIT;
    SML_CHECK(sml::overlay::add_panel(3, "overlay_test", &host, "Same layout", 0, &layout, &draw,
                                      nullptr) == SML_OK);
    SmlUiLayout wide_chars = layout;
    wide_chars.wchar_size = 4; // compiled with IMGUI_USE_WCHAR32
    SML_CHECK(sml::overlay::add_panel(4, "overlay_test", &host, "Other layout", 0, &wide_chars,
                                      &draw, nullptr) == SML_UNSUPPORTED);
    SML_CHECK(sml::overlay::panel_count(1) == 1 && sml::overlay::panel_count(3) == 1);
    SML_CHECK(sml::overlay::panel_count(4) == 0);
    sml::overlay::remove_owner(1);
    sml::overlay::remove_owner(3);
    SML_CHECK(sml::overlay::panel_count(1) == 0);
}

__declspec(noinline) void* return_slot() {
    return _AddressOfReturnAddress();
}

// Plays the game's main function: creates the window and runs the top-level
// message loop from the same frame.
#define PUMP_MAIN(milliseconds, until)                                                             \
    do {                                                                                           \
        const ULONGLONG end_ = GetTickCount64() + (milliseconds);                                  \
        MSG message_;                                                                              \
        while (!(until) && GetTickCount64() < end_) {                                              \
            while (PeekMessageW(&message_, nullptr, 0, 0, PM_REMOVE)) {                            \
                TranslateMessage(&message_);                                                       \
                DispatchMessageW(&message_);                                                       \
            }                                                                                      \
            Sleep(1);                                                                              \
        }                                                                                          \
    } while (false)

__declspec(noinline) void check_tasks(const SmlHost& host) {
    SML_CHECK(sml::overlay::queue_task(1, &host, &count, &g_ran_a) == SML_NOT_INITIALIZED);
    SML_CHECK(sml::overlay::game_window() == nullptr);

    HWND window = CreateWindowExW(0, L"STATIC", L"overlay test", WS_OVERLAPPED, 0, 0, 64, 64,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    SML_CHECK(window != nullptr);
    // Every call this function makes stores its return address in the same
    // stack slot, as in the game's window-creating function.
    sml::overlay::attach_game_window(window, reinterpret_cast<std::uintptr_t>(return_slot()));
    SML_CHECK(sml::overlay::game_window() == window);
    SML_CHECK(!sml::overlay::is_visible());

    sml::overlay::set_fault_handler([](sml::hooks::Owner owner, const std::string& what) {
        g_faults.push_back({owner, what});
    });

    // Not run from a nested loop; run once the top-level loop dispatches.
    SML_CHECK(sml::overlay::queue_task(1, &host, &count, &g_ran_a) == SML_OK);
    nested_pump(300);
    SML_CHECK(g_ran_a == 0);
    PUMP_MAIN(5000, g_ran_a != 0);
    SML_CHECK(g_ran_a == 1);

    // A crashing task disables only its owner; that owner's later tasks in
    // the same batch are dropped.
    SML_CHECK(sml::overlay::queue_task(2, &host, &crash, nullptr) == SML_OK);
    SML_CHECK(sml::overlay::queue_task(2, &host, &count, &g_ran_after_crash) == SML_OK);
    SML_CHECK(sml::overlay::queue_task(3, &host, &count, &g_ran_other) == SML_OK);
    SML_CHECK(sml::overlay::queue_task(4, &host, &throw_cpp, nullptr) == SML_OK);
    SML_CHECK(sml::overlay::queue_task(5, &host, &overflow, nullptr) == SML_OK);
    SML_CHECK(sml::overlay::queue_task(6, &host, &overflow, nullptr) == SML_OK);
    PUMP_MAIN(5000, g_ran_other != 0 && g_faults.size() >= 4);
    SML_CHECK(faulted(2, "crashed with exception 0xC0000005"));
    SML_CHECK(g_ran_after_crash == 0);
    SML_CHECK(g_ran_other == 1);
    SML_CHECK(faulted(4, "threw a C++ exception"));
    // The second overflow is caught too: the guard page was restored.
    SML_CHECK(faulted(5, "0xC00000FD"));
    SML_CHECK(faulted(6, "0xC00000FD"));

    // Tasks of a removed owner are never called.
    SML_CHECK(sml::overlay::queue_task(7, &host, &count, &g_ran_removed) == SML_OK);
    sml::overlay::remove_owner(7);
    PUMP_MAIN(200, false);
    SML_CHECK(g_ran_removed == 0);

    // Once the window is gone or shutdown began, nothing is accepted.
    DestroyWindow(window);
    SML_CHECK(sml::overlay::queue_task(1, &host, &count, &g_ran_a) == SML_FAILED);
    sml::overlay::begin_shutdown();
    SML_CHECK(sml::overlay::queue_task(1, &host, &count, &g_ran_a) == SML_FAILED);
    SML_CHECK(g_ran_a == 1);
}

} // namespace

int wmain() {
    sml::log::global().set_min_level(sml::log::Level::Trace);
    check_parse_key();
    SmlHost host{};
    check_panels(host);
    check_tasks(host);
    for (const Recorded& fault : g_faults) {
        std::printf("fault: owner %u %s\n", fault.owner, fault.what.c_str());
    }
    return sml::test::finish();
}
