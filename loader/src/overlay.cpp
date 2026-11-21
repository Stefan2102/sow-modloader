#include "overlay.h"

#include <windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <dxgi1_4.h>
#include <intrin.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_internal.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "guard.h"
#include "log.h"
#include "text.h"

// Defined, but not declared, in imgui_impl_win32.cpp: maps a key message to
// an ImGuiKey without touching any thread-affine Win32 state.
ImGuiKey ImGui_ImplWin32_KeyEventToImGuiKey(WPARAM wparam, LPARAM lparam);

static_assert(SML_IMGUI_VERSION == IMGUI_VERSION_NUM,
              "plugin_api.h and the vendored Dear ImGui disagree on the version");

namespace sml::overlay {

namespace {

constexpr UINT kTaskMessage = WM_APP + 0x51; // run queued tasks
constexpr UINT kHideMessage = WM_APP + 0x52; // close the menu after an overlay fault
constexpr UINT_PTR kTaskTimer = 0x534D4C31;  // retries tasks deferred by a nested loop
constexpr UINT kTaskTimerMs = 15;
// If the game's top-level message loop has not been recognised once within
// this time, the recognition is assumed not to fit this game build.
constexpr ULONGLONG kMainLoopProbeMs = 2000;
constexpr std::size_t kMaxPanels = 64;
constexpr std::size_t kMaxTasks = 256;
constexpr std::size_t kMaxInputEvents = 256;

enum class State {
    NotStarted = 0,
    Disabled = 1,
    Starting = 2,
    Running = 3,
    Failed = 4,
};

struct Panel {
    hooks::Owner owner = hooks::kLoaderOwner;
    std::string plugin;
    std::string title;
    std::string window_id; // title + "###" + plugin: unique ImGui ID
    const SmlHost* host = nullptr;
    SmlUiPanelDrawFn draw = nullptr;
    void* user = nullptr;
    int slot = 0;
};

using PanelPtr = std::shared_ptr<Panel>;

struct Task {
    hooks::Owner owner = hooks::kLoaderOwner;
    const SmlHost* host = nullptr;
    SmlUiTaskFn fn = nullptr;
    void* user = nullptr;
};

// Input translated on the window thread, where key state, capture and the
// message's own data are valid, and applied to ImGui on the render thread.
enum class InputKind : std::uint8_t {
    MousePos,
    MouseButton,
    MouseWheel,
    Modifiers,
    Key,
    Char,
    Focus
};

struct InputEvent {
    InputKind kind = InputKind::MousePos;
    int value = 0; // button index, ImGuiKey or UTF-16 unit
    bool down = false;
    float x = 0.0f;
    float y = 0.0f;
    bool ctrl = false, shift = false, alt = false, super = false;
};

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT,
                                              const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT,
                                                    DXGI_FORMAT, UINT);
using ResizeBuffers1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT,
                                                     DXGI_FORMAT, UINT, const UINT*,
                                                     IUnknown* const*);

// --- State shared between the window, render and plugin threads ---------------

std::mutex g_mutex; // panels, tasks, queued input, fault handler
std::vector<PanelPtr> g_panels;
std::vector<Task> g_tasks;
std::vector<InputEvent> g_input;
FaultHandler g_fault_handler;
int g_next_slot = 0;
const ImVec4 g_accent(0.86f, 0.69f, 0.28f, 1.00f);

std::atomic<int> g_state{static_cast<int>(State::NotStarted)};
std::atomic<bool> g_visible{false};     // menu toggled open
std::atomic<bool> g_imgui_ready{false}; // ImGui and the swap chain are set up
std::atomic<bool> g_draw_failed{false}; // the overlay gave up for this run
std::atomic<bool> g_task_posted{false};
std::atomic<bool> g_shutting_down{false};
std::atomic<unsigned int> g_toggle_key{VK_INSERT};

// Game window and its thread. Set once by attach_game_window.
std::atomic<HWND> g_window{nullptr};
std::atomic<WNDPROC> g_original_wndproc{nullptr};
std::atomic<std::uintptr_t> g_main_loop_slot{0};

// Window thread only.
int g_cursor_calls = 0; // balanced on close so the game's counter is restored
int g_capture_buttons = 0;
bool g_task_timer_armed = false;
bool g_seen_main_loop = false;
ULONGLONG g_deferred_since = 0;
void* g_dispatch_message_w = nullptr;
void* g_dispatch_message_a = nullptr;

// Render thread only.
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapchain = nullptr;
ID3D11RenderTargetView* g_render_target = nullptr;
std::string g_selected_panel_id;

hooks::HookId g_present_hook = 0;
hooks::HookId g_present1_hook = 0;
hooks::HookId g_resize_hook = 0;
hooks::HookId g_resize1_hook = 0;
PresentFn g_present_original = nullptr;
Present1Fn g_present1_original = nullptr;
ResizeBuffersFn g_resize_original = nullptr;
ResizeBuffers1Fn g_resize1_original = nullptr;

bool is_running() noexcept {
    return g_state.load(std::memory_order_acquire) == static_cast<int>(State::Running);
}

bool is_disabled() noexcept {
    const int state = g_state.load(std::memory_order_acquire);
    return state == static_cast<int>(State::Disabled) ||
           state == static_cast<int>(State::Failed);
}

// The overlay can draw a menu right now.
bool can_draw() noexcept {
    return is_running() && g_imgui_ready.load(std::memory_order_acquire) &&
           !g_draw_failed.load(std::memory_order_acquire);
}

// The menu is open and drawing: input goes to it, not to the game.
bool menu_active() noexcept {
    return g_visible.load(std::memory_order_acquire) && can_draw();
}

// --- Faults -------------------------------------------------------------------

void report_fault(hooks::Owner owner, const guard::Fault& fault, const char* what) {
    const std::string text = std::format("overlay {} {}", what, guard::describe(fault));
    log::error("Overlay: {} of plugin owner {} {}", what, owner, guard::describe(fault));
    // Stop drawing or running this plugin's callbacks immediately, so a
    // faulted panel cannot fault again on the next frame.
    remove_owner(owner);
    FaultHandler handler;
    {
        std::lock_guard lock(g_mutex);
        handler = g_fault_handler;
    }
    if (handler) {
        handler(owner, text);
    }
}

// The overlay itself failed (not a plugin panel): stop drawing for this run
// and give input back to the game. The menu is closed on the window thread,
// which owns the cursor state.
void give_up_drawing(const char* why) {
    if (g_draw_failed.exchange(true)) {
        return;
    }
    g_imgui_ready.store(false);
    log::error("Overlay: {}; the overlay stays disabled for this run", why);
    if (HWND window = g_window.load()) {
        PostMessageW(window, kHideMessage, 0, 0);
    }
}

// --- Input and cursor (window thread) -------------------------------------------

// Messages the game must not receive while the menu is open. System keys are
// left alone so Alt+F4 and similar shortcuts keep working.
bool is_game_input(UINT message) noexcept {
    switch (message) {
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_CHAR:
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    case WM_INPUT:
        return true;
    default:
        return false;
    }
}

void push_input(const InputEvent& event) {
    try {
        std::lock_guard lock(g_mutex);
        if (g_input.size() < kMaxInputEvents) {
            g_input.push_back(event);
        }
    } catch (...) {
        // Losing an input event is better than failing the game's WndProc.
    }
}

bool key_down(int vk) noexcept {
    return (GetKeyState(vk) & 0x8000) != 0;
}

void push_modifiers() {
    InputEvent event;
    event.kind = InputKind::Modifiers;
    event.ctrl = key_down(VK_CONTROL);
    event.shift = key_down(VK_SHIFT);
    event.alt = key_down(VK_MENU);
    event.super = key_down(VK_LWIN) || key_down(VK_RWIN);
    push_input(event);
}

void push_button(HWND window, int button, bool down) {
    // Capture keeps mouse-up and drag positions coming while the cursor is
    // outside the window; it only works on the window's own thread.
    if (down) {
        if (g_capture_buttons == 0 && GetCapture() == nullptr) {
            SetCapture(window);
        }
        g_capture_buttons |= 1 << button;
    } else {
        g_capture_buttons &= ~(1 << button);
        if (g_capture_buttons == 0 && GetCapture() == window) {
            ReleaseCapture();
        }
    }
    InputEvent event;
    event.kind = InputKind::MouseButton;
    event.value = button;
    event.down = down;
    push_input(event);
}

void translate_input(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    InputEvent event;
    switch (message) {
    case WM_MOUSEMOVE:
        event.kind = InputKind::MousePos;
        event.x = static_cast<float>(GET_X_LPARAM(lparam));
        event.y = static_cast<float>(GET_Y_LPARAM(lparam));
        push_input(event);
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        push_button(window, 0, true);
        break;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
        push_button(window, 1, true);
        break;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
        push_button(window, 2, true);
        break;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
        push_button(window, GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? 3 : 4, true);
        break;
    case WM_LBUTTONUP:
        push_button(window, 0, false);
        break;
    case WM_RBUTTONUP:
        push_button(window, 1, false);
        break;
    case WM_MBUTTONUP:
        push_button(window, 2, false);
        break;
    case WM_XBUTTONUP:
        push_button(window, GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? 3 : 4, false);
        break;
    case WM_MOUSEWHEEL:
        event.kind = InputKind::MouseWheel;
        event.y = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam)) / WHEEL_DELTA;
        push_input(event);
        break;
    case WM_MOUSEHWHEEL:
        event.kind = InputKind::MouseWheel;
        event.x = -static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam)) / WHEEL_DELTA;
        push_input(event);
        break;
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        if (wparam < 256) {
            push_modifiers();
            event.kind = InputKind::Key;
            event.value = static_cast<int>(ImGui_ImplWin32_KeyEventToImGuiKey(wparam, lparam));
            event.down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
            if (event.value != ImGuiKey_None) {
                push_input(event);
            }
        }
        break;
    case WM_CHAR:
        event.kind = InputKind::Char;
        if (IsWindowUnicode(window)) {
            event.value = static_cast<int>(wparam & 0xFFFF);
        } else {
            wchar_t wide = 0;
            const char narrow = static_cast<char>(wparam & 0xFF);
            MultiByteToWideChar(CP_ACP, MB_PRECOMPOSED, &narrow, 1, &wide, 1);
            event.value = wide;
        }
        if (event.value != 0) {
            push_input(event);
        }
        break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        event.kind = InputKind::Focus;
        event.down = message == WM_SETFOCUS;
        push_input(event);
        break;
    default:
        break;
    }
}

void set_visible(HWND window, bool visible) {
    if (g_visible.exchange(visible) == visible) {
        return;
    }
    if (visible) {
        while (ShowCursor(TRUE) < 0) {
            ++g_cursor_calls;
        }
        ++g_cursor_calls;
        ClipCursor(nullptr);
        push_modifiers();
        log::info("Overlay: menu opened");
    } else {
        while (g_cursor_calls > 0) {
            ShowCursor(FALSE);
            --g_cursor_calls;
        }
        if (g_capture_buttons != 0 && GetCapture() == window) {
            ReleaseCapture();
        }
        g_capture_buttons = 0;
        {
            std::lock_guard lock(g_mutex);
            g_input.clear();
        }
        log::info("Overlay: menu closed");
    }
}

// --- Input (render thread) -----------------------------------------------------

void drain_input() {
    std::vector<InputEvent> events;
    {
        std::lock_guard lock(g_mutex);
        events.swap(g_input);
    }
    ImGuiIO& io = ImGui::GetIO();
    for (const InputEvent& event : events) {
        switch (event.kind) {
        case InputKind::MousePos:
            io.AddMousePosEvent(event.x, event.y);
            break;
        case InputKind::MouseButton:
            io.AddMouseButtonEvent(event.value, event.down);
            break;
        case InputKind::MouseWheel:
            io.AddMouseWheelEvent(event.x, event.y);
            break;
        case InputKind::Modifiers:
            io.AddKeyEvent(ImGuiMod_Ctrl, event.ctrl);
            io.AddKeyEvent(ImGuiMod_Shift, event.shift);
            io.AddKeyEvent(ImGuiMod_Alt, event.alt);
            io.AddKeyEvent(ImGuiMod_Super, event.super);
            break;
        case InputKind::Key:
            io.AddKeyEvent(static_cast<ImGuiKey>(event.value), event.down);
            break;
        case InputKind::Char:
            io.AddInputCharacterUTF16(static_cast<ImWchar16>(event.value));
            break;
        case InputKind::Focus:
            io.AddFocusEvent(event.down);
            break;
        }
    }
}

// --- Task queue ---------------------------------------------------------------

// Posts the task message unless one is already pending. False if it could
// not be posted (the window is gone).
bool post_task_message(HWND window) {
    if (window == nullptr) {
        return false;
    }
    bool expected = false;
    if (!g_task_posted.compare_exchange_strong(expected, true)) {
        return true;
    }
    if (!PostMessageW(window, kTaskMessage, 0, 0)) {
        g_task_posted.store(false);
        return false;
    }
    return true;
}

struct TaskCall {
    const Task* task;
};

void drain_tasks_impl() {
    std::vector<Task> tasks;
    {
        std::lock_guard lock(g_mutex);
        tasks.swap(g_tasks);
    }

    std::vector<hooks::Owner> faulted;
    for (const Task& task : tasks) {
        // A plugin whose task just faulted is disabled; its later tasks in
        // this batch must not run against the state it left behind.
        if (std::find(faulted.begin(), faulted.end(), task.owner) != faulted.end()) {
            continue;
        }
        guard::Fault fault;
        TaskCall call{&task};
        const bool ok = guard::call(
            [](void* c) {
                const Task* t = static_cast<TaskCall*>(c)->task;
                t->fn(t->host, t->user);
            },
            &call, fault);
        if (!ok) {
            faulted.push_back(task.owner);
            report_fault(task.owner, fault, "task");
        }
    }

    bool more = false;
    {
        std::lock_guard lock(g_mutex);
        more = !g_tasks.empty();
    }
    if (more) {
        post_task_message(g_window.load());
    }
}

void drain_tasks() {
    try {
        drain_tasks_impl();
    } catch (...) {
        // A bad allocation here must not escape into the game's message loop.
    }
}

// True if the stack slot recorded at window creation currently holds the
// return address of a `call [DispatchMessageW]` instruction: the game's
// top-level loop, not a nested one, is dispatching this message.
bool slot_returns_from_dispatch(std::uintptr_t slot) noexcept {
    __try {
        const std::uintptr_t ret = *reinterpret_cast<const std::uintptr_t*>(slot);
        const auto* call = reinterpret_cast<const std::uint8_t*>(ret - 6);
        if (call[0] != 0xFF || call[1] != 0x15) { // call qword ptr [rip+rel32]
            return false;
        }
        std::int32_t rel = 0;
        std::memcpy(&rel, call + 2, sizeof(rel));
        void* const target = *reinterpret_cast<void* const*>(ret + static_cast<std::intptr_t>(rel));
        return target != nullptr &&
               (target == g_dispatch_message_w || target == g_dispatch_message_a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool main_loop_dispatching() noexcept {
    const std::uintptr_t slot = g_main_loop_slot.load(std::memory_order_acquire);
    if (slot == 0) {
        return true; // not known: every message loop counts
    }
    // The slot lies in a caller's frame, above this one.
    if (reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress()) >= slot) {
        return false;
    }
    return slot_returns_from_dispatch(slot);
}

// Runs queued tasks if the game's top-level loop is dispatching; otherwise
// retries on a timer, so a nested loop the game runs while it waits inside
// its own code never runs plugin tasks halfway through a game operation.
void run_tasks_from(HWND window) {
    if (main_loop_dispatching()) {
        g_seen_main_loop = true;
        g_deferred_since = 0;
        if (g_task_timer_armed) {
            KillTimer(window, kTaskTimer);
            g_task_timer_armed = false;
        }
        drain_tasks();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (g_deferred_since == 0) {
        g_deferred_since = now;
    }
    if (!g_seen_main_loop && now - g_deferred_since > kMainLoopProbeMs) {
        // The top-level loop was never recognised: this game build calls
        // DispatchMessage differently. Fall back to any loop rather than
        // never running tasks.
        g_main_loop_slot.store(0);
        log::warn("Overlay: the game's main message loop was not recognised; game-thread tasks "
                  "now run from any message loop");
        run_tasks_from(window);
        return;
    }
    if (!g_task_timer_armed) {
        g_task_timer_armed = SetTimer(window, kTaskTimer, kTaskTimerMs, nullptr) != 0;
    }
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (!g_seen_main_loop && g_main_loop_slot.load(std::memory_order_relaxed) != 0 &&
        main_loop_dispatching()) {
        g_seen_main_loop = true;
    }
    if (message == kTaskMessage) {
        g_task_posted.store(false);
        run_tasks_from(window);
        return 0;
    }
    if (message == WM_TIMER && wparam == kTaskTimer) {
        run_tasks_from(window);
        return 0;
    }
    if (message == kHideMessage) {
        set_visible(window, false);
        return 0;
    }
    if (message == WM_KEYDOWN && can_draw() && (lparam & 0x40000000) == 0 &&
        static_cast<unsigned int>(wparam) == g_toggle_key.load()) {
        set_visible(window, !g_visible.load());
        return 0;
    }
    if (menu_active()) {
        if (message == WM_SETCURSOR && LOWORD(lparam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        translate_input(window, message, wparam, lparam);
        if (message == WM_INPUT) {
            // Raw input must still be cleaned up by DefWindowProc.
            return DefWindowProcW(window, message, wparam, lparam);
        }
        if (is_game_input(message)) {
            return 0;
        }
    } else if (g_visible.load(std::memory_order_acquire) && message == WM_KILLFOCUS) {
        // Toggled open but not drawing (e.g. before the first frame).
        set_visible(window, false);
    }
    if (WNDPROC original = g_original_wndproc.load(std::memory_order_acquire)) {
        return CallWindowProcW(original, window, message, wparam, lparam);
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

// --- Panels -------------------------------------------------------------------

std::string format_key(unsigned int key) {
    switch (key) {
    case VK_INSERT: return "Insert";
    case VK_DELETE: return "Delete";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "PgUp";
    case VK_NEXT: return "PgDn";
    case VK_PAUSE: return "Pause";
    case VK_SCROLL: return "ScrollLock";
    case VK_TAB: return "Tab";
    case VK_SPACE: return "Space";
    case VK_BACK: return "Backspace";
    case VK_RETURN: return "Enter";
    case VK_ESCAPE: return "Escape";
    default: break;
    }
    if (key >= VK_F1 && key <= VK_F24) {
        return std::format("F{}", key - VK_F1 + 1);
    }
    if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) {
        return std::format("Numpad{}", key - VK_NUMPAD0);
    }
    if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) {
        return std::string(1, static_cast<char>(key));
    }
    return std::format("0x{:02X}", key);
}

struct PanelCall {
    SmlUiPanelDrawFn draw;
    const SmlHost* host;
    void* user;
};

// Draws one plugin panel. A panel that faults after BeginChild, PushID,
// PushStyleVar or similar leaves ImGui's stacks unbalanced; they are wound
// back to where they were before the call so the shell window still closes
// correctly.
bool draw_panel(const Panel& panel, guard::Fault& fault) {
    ImGuiErrorRecoveryState state;
    ImGui::ErrorRecoveryStoreState(&state);
    PanelCall call{panel.draw, panel.host, panel.user};
    const bool ok = guard::call(
        [](void* c) {
            auto* p = static_cast<PanelCall*>(c);
            p->draw(p->host, p->user);
        },
        &call, fault);
    if (!ok) {
        ImGui::ErrorRecoveryTryToRecoverState(&state);
    }
    return ok;
}

void draw_panels() {
    std::vector<PanelPtr> panels;
    {
        std::lock_guard lock(g_mutex);
        panels = g_panels;
    }
    panels.erase(std::remove_if(panels.begin(), panels.end(),
                                [](const PanelPtr& panel) {
                                    return panel == nullptr || panel->draw == nullptr;
                                }),
                 panels.end());

    PanelPtr selected;
    for (const PanelPtr& panel : panels) {
        if (panel->window_id == g_selected_panel_id) {
            selected = panel;
            break;
        }
    }
    if (!selected && !panels.empty()) {
        selected = panels.front();
        g_selected_panel_id = selected->window_id;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(1180.0f, 760.0f), ImGuiCond_FirstUseEver);
    const float largest = std::numeric_limits<float>::max();
    ImGui::SetNextWindowSizeConstraints(ImVec2(880.0f, 560.0f), ImVec2(largest, largest));
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
               viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
        ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));

    if (!ImGui::Begin("###SowModloader", nullptr,
                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    ImGui::TextColored(g_accent, "SOW MODLOADER");
    ImGui::SameLine();
    ImGui::TextDisabled("plugin overlay");
    const std::string hint = format_key(g_toggle_key.load()) + " closes the menu";
    const float hint_width = ImGui::CalcTextSize(hint.c_str()).x;
    const float hint_space = ImGui::GetContentRegionAvail().x - hint_width;
    ImGui::SameLine(ImGui::GetCursorPosX() + std::max(0.0f, hint_space));
    ImGui::TextDisabled("%s", hint.c_str());
    ImGui::Separator();

    const float footer_height = ImGui::GetTextLineHeightWithSpacing() + 8.0f;
    const float body_height = std::max(0.0f, ImGui::GetContentRegionAvail().y - footer_height);

    // Always-visible left mod column.
    ImGui::BeginChild("##nav", ImVec2(215.0f, body_height), true);
    ImGui::TextDisabled("MODS");
    ImGui::Separator();
    ImGui::Spacing();
    if (panels.empty()) {
        ImGui::TextDisabled("No mod panels");
    } else {
        for (std::size_t i = 0; i < panels.size(); ++i) {
            const bool is_selected = panels[i] == selected;
            ImGui::PushID(static_cast<int>(i));
            if (is_selected) {
                ImGui::PushStyleColor(ImGuiCol_Text, g_accent);
            }
            const std::string label = "  " + panels[i]->title;
            if (ImGui::Selectable(label.c_str(), is_selected, ImGuiSelectableFlags_None,
                                  ImVec2(0.0f, 32.0f))) {
                selected = panels[i];
                g_selected_panel_id = selected->window_id;
            }
            if (is_selected) {
                ImGui::PopStyleColor();
                const ImVec2 item_min = ImGui::GetItemRectMin();
                const ImVec2 item_max = ImGui::GetItemRectMax();
                ImGui::GetWindowDrawList()->AddRectFilled(
                    ImVec2(item_min.x, item_min.y + 3.0f),
                    ImVec2(item_min.x + 3.0f, item_max.y - 3.0f),
                    ImGui::ColorConvertFloat4ToU32(g_accent), 1.5f);
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("##content", ImVec2(0.0f, body_height), true);
    std::optional<std::pair<hooks::Owner, guard::Fault>> fault;
    if (selected) {
        guard::Fault panel_fault;
        if (!draw_panel(*selected, panel_fault)) {
            fault.emplace(selected->owner, panel_fault);
        }
    } else {
        ImGui::TextDisabled("No plugin panels are registered.");
    }
    ImGui::EndChild();

    ImGui::Separator();
    if (selected && selected->host != nullptr) {
        const SmlVersion& game = selected->host->game_version;
        const SmlVersion& loader = selected->host->loader_version;
        const std::string footer = std::format(
            "Game {}.{}.{}.{}  \xE2\x80\xA2  Sow Modloader {}.{}.{}.{}", game.major, game.minor,
            game.build, game.revision, loader.major, loader.minor, loader.build,
            loader.revision);
        ImGui::TextDisabled("%s", footer.c_str());
    } else {
        ImGui::TextDisabled("Sow Modloader");
    }
    ImGui::End();

    if (fault) {
        report_fault(fault->first, fault->second, "panel");
    }
}

// --- Direct3D -----------------------------------------------------------------

bool create_render_target(IDXGISwapChain* swap_chain) {
    if (g_render_target != nullptr) {
        g_render_target->Release();
        g_render_target = nullptr;
    }
    ID3D11Texture2D* back_buffer = nullptr;
    if (swap_chain == nullptr || g_device == nullptr ||
        FAILED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                     reinterpret_cast<void**>(&back_buffer))) ||
        back_buffer == nullptr) {
        return false;
    }
    const HRESULT result = g_device->CreateRenderTargetView(back_buffer, nullptr, &g_render_target);
    back_buffer->Release();
    return SUCCEEDED(result) && g_render_target != nullptr;
}

bool acquire_swapchain(IDXGISwapChain* swap_chain) {
    ID3D11Device* device = nullptr;
    if (FAILED(swap_chain->GetDevice(__uuidof(ID3D11Device),
                                     reinterpret_cast<void**>(&device))) ||
        device == nullptr) {
        return false;
    }
    if (g_device == nullptr) {
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        if (context == nullptr) {
            device->Release();
            return false;
        }
        g_device = device;
        g_context = context;
    } else if (g_device != device) {
        // A new device also means new ImGui device objects and a new context;
        // a game that recreates its device normally reloads the whole renderer.
        device->Release();
        return false;
    } else {
        device->Release();
    }
    g_swapchain = swap_chain;
    return create_render_target(swap_chain);
}

// True if the swap chain presents into the game's main window. Other swap
// chains in the process (a plugin's, a capture tool's) are left alone.
bool is_game_swapchain(IDXGISwapChain* swap_chain) {
    const HWND game = g_window.load(std::memory_order_acquire);
    DXGI_SWAP_CHAIN_DESC description{};
    return game != nullptr && SUCCEEDED(swap_chain->GetDesc(&description)) &&
           description.OutputWindow == game;
}

void setup_style(HWND window) {
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark();

    const ImVec4 gold(0.86f, 0.69f, 0.28f, 1.00f);
    const ImVec4 gold_bright(0.95f, 0.79f, 0.38f, 1.00f);

    style.WindowPadding = ImVec2(14.0f, 12.0f);
    style.FramePadding = ImVec2(10.0f, 6.0f);
    style.CellPadding = ImVec2(8.0f, 6.0f);
    style.ItemSpacing = ImVec2(9.0f, 7.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 5.0f);
    style.IndentSpacing = 18.0f;
    style.ScrollbarSize = 12.0f;
    style.GrabMinSize = 9.0f;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.TabBorderSize = 0.0f;
    style.TabBarBorderSize = 1.0f;
    style.WindowRounding = 6.0f;
    style.ChildRounding = 5.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 5.0f;
    style.ScrollbarRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 4.0f;
    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    style.WindowMenuButtonPosition = ImGuiDir_None;
    style.SelectableTextAlign = ImVec2(0.0f, 0.5f);

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = ImVec4(0.90f, 0.90f, 0.90f, 1.00f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.50f, 0.50f, 0.50f, 1.00f);
    c[ImGuiCol_WindowBg] = ImVec4(0.04f, 0.04f, 0.04f, 0.98f);
    c[ImGuiCol_ChildBg] = ImVec4(0.06f, 0.06f, 0.06f, 1.00f);
    c[ImGuiCol_PopupBg] = ImVec4(0.05f, 0.05f, 0.05f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(0.15f, 0.15f, 0.15f, 1.00f);
    c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_FrameBg] = ImVec4(0.09f, 0.09f, 0.09f, 1.00f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.14f, 0.14f, 0.14f, 1.00f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.18f, 0.18f, 0.18f, 1.00f);
    c[ImGuiCol_TitleBg] = ImVec4(0.03f, 0.03f, 0.03f, 1.00f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.05f, 0.05f, 0.05f, 1.00f);
    c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.03f, 0.03f, 0.03f, 0.90f);
    c[ImGuiCol_MenuBarBg] = ImVec4(0.05f, 0.05f, 0.05f, 1.00f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0.04f, 0.04f, 0.04f, 1.00f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.18f, 0.18f, 0.18f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.28f, 0.28f, 0.28f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive] = gold;
    c[ImGuiCol_CheckMark] = gold_bright;
    c[ImGuiCol_SliderGrab] = gold;
    c[ImGuiCol_SliderGrabActive] = gold_bright;
    c[ImGuiCol_Button] = ImVec4(0.10f, 0.10f, 0.10f, 1.00f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.16f, 0.16f, 0.16f, 1.00f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.21f, 0.21f, 0.21f, 1.00f);
    c[ImGuiCol_Header] = ImVec4(0.12f, 0.12f, 0.12f, 1.00f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.16f, 0.16f, 0.16f, 1.00f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.20f, 0.20f, 0.20f, 1.00f);
    c[ImGuiCol_Separator] = ImVec4(0.14f, 0.14f, 0.14f, 1.00f);
    c[ImGuiCol_SeparatorHovered] = ImVec4(gold.x, gold.y, gold.z, 0.50f);
    c[ImGuiCol_SeparatorActive] = gold_bright;
    c[ImGuiCol_ResizeGrip] = ImVec4(0.20f, 0.20f, 0.20f, 0.50f);
    c[ImGuiCol_ResizeGripHovered] = ImVec4(gold.x, gold.y, gold.z, 0.55f);
    c[ImGuiCol_ResizeGripActive] = gold_bright;
    c[ImGuiCol_Tab] = ImVec4(0.08f, 0.08f, 0.08f, 1.00f);
    c[ImGuiCol_TabHovered] = ImVec4(0.15f, 0.15f, 0.15f, 1.00f);
    c[ImGuiCol_TabSelected] = ImVec4(0.12f, 0.12f, 0.12f, 1.00f);
    c[ImGuiCol_TabSelectedOverline] = gold_bright;
    c[ImGuiCol_TabDimmed] = ImVec4(0.06f, 0.06f, 0.06f, 1.00f);
    c[ImGuiCol_TabDimmedSelected] = ImVec4(0.10f, 0.10f, 0.10f, 1.00f);
    c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(gold.x, gold.y, gold.z, 0.50f);
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.08f, 0.08f, 0.08f, 1.00f);
    c[ImGuiCol_TableBorderStrong] = ImVec4(0.16f, 0.16f, 0.16f, 1.00f);
    c[ImGuiCol_TableBorderLight] = ImVec4(0.11f, 0.11f, 0.11f, 1.00f);
    c[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.025f);
    c[ImGuiCol_TextSelectedBg] = ImVec4(gold.x, gold.y, gold.z, 0.25f);
    c[ImGuiCol_NavCursor] = gold_bright;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.65f);

    float scale = ImGui_ImplWin32_GetDpiScaleForHwnd(window);
    if (!(scale > 0.0f)) {
        scale = 1.0f;
    }
    wchar_t windows_dir[MAX_PATH] = {};
    if (GetWindowsDirectoryW(windows_dir, MAX_PATH) > 0) {
        const std::filesystem::path font =
            std::filesystem::path(windows_dir) / L"Fonts" / L"segoeui.ttf";
        std::error_code ec;
        if (std::filesystem::is_regular_file(font, ec)) {
            const std::string path = to_utf8(font.native());
            ImGui::GetIO().Fonts->AddFontFromFileTTF(path.c_str(), 16.0f * scale);
        }
    }
}

bool initialize_imgui(IDXGISwapChain* swap_chain) {
    log::info("Overlay: first frame on thread {}", GetCurrentThreadId());
    const HWND window = g_window.load();
    if (!acquire_swapchain(swap_chain)) {
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    setup_style(window);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // keep the game folder clean
    io.LogFilename = nullptr;
    // The cursor shape is set on the window thread (WM_SETCURSOR), not from
    // the render thread.
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    // A faulting panel is wound back by the loader; never assert on it.
    io.ConfigErrorRecovery = true;
    io.ConfigErrorRecoveryEnableAssert = false;
    io.ConfigErrorRecoveryEnableTooltip = false;
    ImGui_ImplWin32_Init(window);
    if (!ImGui_ImplDX11_Init(g_device, g_context)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }
    g_imgui_ready.store(true);
    log::info("Overlay: ready on window 0x{:X}", reinterpret_cast<unsigned long long>(window));
    return true;
}

// Puts back the render target the game had bound before the overlay drew.
struct RenderTargetBackup {
    ID3D11RenderTargetView* target = nullptr;
    ID3D11DepthStencilView* depth = nullptr;

    RenderTargetBackup() { g_context->OMGetRenderTargets(1, &target, &depth); }
    ~RenderTargetBackup() {
        g_context->OMSetRenderTargets(1, &target, depth);
        if (target != nullptr) {
            target->Release();
        }
        if (depth != nullptr) {
            depth->Release();
        }
    }
    RenderTargetBackup(const RenderTargetBackup&) = delete;
    RenderTargetBackup& operator=(const RenderTargetBackup&) = delete;
};

void frame(IDXGISwapChain* swap_chain) {
    if (g_draw_failed.load() || !is_running()) {
        return;
    }
    if (!g_imgui_ready.load()) {
        if (!is_game_swapchain(swap_chain)) {
            return;
        }
        if (!initialize_imgui(swap_chain)) {
            give_up_drawing("cannot initialise the Direct3D 11 overlay");
            return;
        }
    }
    if (swap_chain != g_swapchain) {
        if (!is_game_swapchain(swap_chain)) {
            return;
        }
        // The game replaced its swap chain. Rebuild what is tied to the old
        // one; the ImGui context itself stays.
        if (!acquire_swapchain(swap_chain)) {
            give_up_drawing("cannot bind the game's new swap chain");
            return;
        }
    }
    if (!g_visible.load(std::memory_order_acquire)) {
        return;
    }
    if (g_render_target == nullptr && !create_render_target(swap_chain)) {
        return;
    }

    drain_input();
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    draw_panels();
    ImGui::Render();
    RenderTargetBackup backup;
    g_context->OMSetRenderTargets(1, &g_render_target, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

bool guarded_frame(IDXGISwapChain* swap_chain) {
    guard::Fault fault;
    const bool ok =
        guard::call([](void* c) { frame(static_cast<IDXGISwapChain*>(c)); }, swap_chain, fault);
    if (!ok) {
        give_up_drawing(("drawing " + guard::describe(fault)).c_str());
    }
    return ok;
}

HRESULT STDMETHODCALLTYPE present_detour(IDXGISwapChain* swap_chain, UINT sync_interval,
                                         UINT flags) {
    // DXGI_PRESENT_TEST only asks whether the window is occluded; nothing
    // is shown, so nothing is drawn.
    if ((flags & DXGI_PRESENT_TEST) == 0) {
        guarded_frame(swap_chain);
    }
    return g_present_original(swap_chain, sync_interval, flags);
}

HRESULT STDMETHODCALLTYPE present1_detour(IDXGISwapChain1* swap_chain, UINT sync_interval,
                                          UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) {
    if ((flags & DXGI_PRESENT_TEST) == 0) {
        guarded_frame(reinterpret_cast<IDXGISwapChain*>(swap_chain));
    }
    return g_present1_original(swap_chain, sync_interval, flags, parameters);
}

HRESULT STDMETHODCALLTYPE resize_buffers_detour(IDXGISwapChain* swap_chain, UINT buffer_count,
                                                UINT width, UINT height, DXGI_FORMAT format,
                                                UINT flags) {
    // The render target keeps a reference to a back buffer; DXGI refuses to
    // resize while one is held.
    const bool ours = swap_chain == g_swapchain;
    if (ours && g_render_target != nullptr) {
        g_render_target->Release();
        g_render_target = nullptr;
    }
    const HRESULT result =
        g_resize_original(swap_chain, buffer_count, width, height, format, flags);
    if (ours && SUCCEEDED(result) && g_imgui_ready.load()) {
        create_render_target(swap_chain);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE resize_buffers1_detour(IDXGISwapChain3* swap_chain, UINT buffer_count,
                                                 UINT width, UINT height, DXGI_FORMAT format,
                                                 UINT flags, const UINT* node_mask,
                                                 IUnknown* const* present_queue) {
    IDXGISwapChain* base = reinterpret_cast<IDXGISwapChain*>(swap_chain);
    const bool ours = base == g_swapchain;
    if (ours && g_render_target != nullptr) {
        g_render_target->Release();
        g_render_target = nullptr;
    }
    const HRESULT result = g_resize1_original(swap_chain, buffer_count, width, height, format,
                                              flags, node_mask, present_queue);
    if (ours && SUCCEEDED(result) && g_imgui_ready.load()) {
        create_render_target(base);
    }
    return result;
}

// --- Hook installation --------------------------------------------------------

bool install_hook(void* target, void* detour, void** original, hooks::HookId* id,
                  const char* name) {
    if (target == nullptr) {
        log::warn("Overlay: {} is not available", name);
        return false;
    }
    hooks::Status status = hooks::create(hooks::kLoaderOwner, target, detour, original, id);
    if (status == hooks::Status::Ok) {
        status = hooks::enable(hooks::kLoaderOwner, *id);
    }
    if (status != hooks::Status::Ok) {
        log::warn("Overlay: cannot hook {}: {}", name, hooks::status_text(status));
        return false;
    }
    return true;
}

struct DummySurface {
    HWND window = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swap_chain = nullptr;

    ~DummySurface() {
        if (swap_chain != nullptr) {
            swap_chain->Release();
        }
        if (context != nullptr) {
            context->Release();
        }
        if (device != nullptr) {
            device->Release();
        }
        if (window != nullptr) {
            DestroyWindow(window);
        }
    }
};

HMODULE loader_module() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&loader_module), &module);
    return module;
}

bool create_dummy_surface(DummySurface& surface) {
    // Owned by the loader's module, so it can never be taken for the game's
    // main window.
    surface.window = CreateWindowExW(0, L"STATIC", L"sow-modloader overlay", WS_OVERLAPPED, 0, 0, 1,
                                     1, nullptr, nullptr, loader_module(), nullptr);
    if (surface.window == nullptr) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC description{};
    description.BufferCount = 1;
    description.BufferDesc.Width = 1;
    description.BufferDesc.Height = 1;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.OutputWindow = surface.window;
    description.SampleDesc.Count = 1;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    for (D3D_DRIVER_TYPE driver : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        const HRESULT result = D3D11CreateDeviceAndSwapChain(
            nullptr, driver, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &description,
            &surface.swap_chain, &surface.device, nullptr, &surface.context);
        if (SUCCEEDED(result)) {
            return true;
        }
    }
    return false;
}

bool layout_matches(const SmlUiLayout& theirs) {
    const SmlUiLayout ours = SML_UI_LAYOUT_INIT;
    return theirs.size >= ours.size && theirs.imgui_version == ours.imgui_version &&
           theirs.io_size == ours.io_size && theirs.style_size == ours.style_size &&
           theirs.draw_vert_size == ours.draw_vert_size &&
           theirs.draw_idx_size == ours.draw_idx_size && theirs.wchar_size == ours.wchar_size &&
           theirs.draw_cmd_size == ours.draw_cmd_size;
}

} // namespace

bool parse_key(std::string_view text, unsigned int& key) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    if (text.empty()) {
        return false;
    }

    static constexpr struct {
        std::string_view name;
        unsigned int key;
    } kNames[] = {
        {"insert", VK_INSERT},   {"delete", VK_DELETE}, {"home", VK_HOME},
        {"end", VK_END},         {"pageup", VK_PRIOR},  {"pgup", VK_PRIOR},
        {"pagedown", VK_NEXT},   {"pgdn", VK_NEXT},     {"pause", VK_PAUSE},
        {"scrolllock", VK_SCROLL}, {"tab", VK_TAB},    {"space", VK_SPACE},
        {"backspace", VK_BACK},  {"enter", VK_RETURN},  {"escape", VK_ESCAPE},
        {"numpad0", VK_NUMPAD0}, {"numpad1", VK_NUMPAD1}, {"numpad2", VK_NUMPAD2},
        {"numpad3", VK_NUMPAD3}, {"numpad4", VK_NUMPAD4}, {"numpad5", VK_NUMPAD5},
        {"numpad6", VK_NUMPAD6}, {"numpad7", VK_NUMPAD7}, {"numpad8", VK_NUMPAD8},
        {"numpad9", VK_NUMPAD9},
    };
    for (const auto& entry : kNames) {
        if (iequals(text, entry.name)) {
            key = entry.key;
            return true;
        }
    }

    if ((text.size() == 2 || text.size() == 3) && (text[0] == 'F' || text[0] == 'f')) {
        unsigned int number = 0;
        const auto [ptr, error] =
            std::from_chars(text.data() + 1, text.data() + text.size(), number);
        if (error == std::errc{} && ptr == text.data() + text.size() && number >= 1 &&
            number <= 24) {
            key = VK_F1 + number - 1;
            return true;
        }
        return false;
    }

    if (text.size() == 1) {
        const char c = text[0];
        if (c >= 'A' && c <= 'Z') {
            key = static_cast<unsigned int>(c);
            return true;
        }
        if (c >= 'a' && c <= 'z') {
            key = static_cast<unsigned int>(c - 'a' + 'A');
            return true;
        }
        if (c >= '0' && c <= '9') {
            key = static_cast<unsigned int>(c);
            return true;
        }
    }

    if (text.size() >= 3 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        unsigned long value = 0;
        const auto [ptr, error] =
            std::from_chars(text.data() + 2, text.data() + text.size(), value, 16);
        if (error == std::errc{} && ptr == text.data() + text.size() && value >= 1 &&
            value <= 0xFF) {
            key = static_cast<unsigned int>(value);
            return true;
        }
    }
    return false;
}

void initialize(const Settings& settings) {
    if (g_state.load(std::memory_order_acquire) != static_cast<int>(State::NotStarted)) {
        return;
    }
    g_toggle_key.store(settings.toggle_key != 0 ? settings.toggle_key : VK_INSERT);
    if (!settings.enabled) {
        g_state.store(static_cast<int>(State::Disabled));
        log::info("Overlay: disabled in loader.ini");
        return;
    }
    g_state.store(static_cast<int>(State::Starting));

    DummySurface surface;
    if (!create_dummy_surface(surface) || surface.swap_chain == nullptr) {
        g_state.store(static_cast<int>(State::Failed));
        log::warn("Overlay: cannot create a Direct3D 11 device; the menu is unavailable");
        return;
    }

    void** vtable = *reinterpret_cast<void***>(surface.swap_chain);
    void* present_target = vtable[8];
    void* resize_target = vtable[13];

    void* present1_target = nullptr;
    IDXGISwapChain1* swap_chain1 = nullptr;
    if (SUCCEEDED(surface.swap_chain->QueryInterface(
            __uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&swap_chain1))) &&
        swap_chain1 != nullptr) {
        void** vtable1 = *reinterpret_cast<void***>(swap_chain1);
        present1_target = vtable1[22];
        swap_chain1->Release();
    }

    const bool present_ok = install_hook(present_target,
                                         reinterpret_cast<void*>(&present_detour),
                                         reinterpret_cast<void**>(&g_present_original),
                                         &g_present_hook, "IDXGISwapChain::Present");
    const bool present1_ok =
        present1_target != nullptr &&
        install_hook(present1_target, reinterpret_cast<void*>(&present1_detour),
                     reinterpret_cast<void**>(&g_present1_original), &g_present1_hook,
                     "IDXGISwapChain1::Present1");
    if (!present_ok && !present1_ok) {
        g_state.store(static_cast<int>(State::Failed));
        log::warn("Overlay: no frame hook could be installed; the menu is unavailable");
        return;
    }
    if (!install_hook(resize_target, reinterpret_cast<void*>(&resize_buffers_detour),
                      reinterpret_cast<void**>(&g_resize_original), &g_resize_hook,
                      "IDXGISwapChain::ResizeBuffers")) {
        log::warn("Overlay: resizing the game window may leave the menu blank");
    }
    IDXGISwapChain3* swap_chain3 = nullptr;
    if (SUCCEEDED(surface.swap_chain->QueryInterface(
            __uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&swap_chain3))) &&
        swap_chain3 != nullptr) {
        void** vtable3 = *reinterpret_cast<void***>(swap_chain3);
        void* resize1_target = vtable3[39];
        swap_chain3->Release();
        if (!install_hook(resize1_target, reinterpret_cast<void*>(&resize_buffers1_detour),
                          reinterpret_cast<void**>(&g_resize1_original), &g_resize1_hook,
                          "IDXGISwapChain3::ResizeBuffers1")) {
            log::warn("Overlay: resizing a flip-model swap chain may leave the menu blank");
        }
    }

    g_state.store(static_cast<int>(State::Running));
    log::info("Overlay: waiting for the game's first frame (toggle key 0x{:X})",
              g_toggle_key.load());
}

void attach_game_window(void* window_handle, std::uintptr_t main_loop_slot) {
    HWND window = static_cast<HWND>(window_handle);
    if (window == nullptr || g_window.load() != nullptr) {
        return;
    }
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        g_dispatch_message_w = reinterpret_cast<void*>(GetProcAddress(user32, "DispatchMessageW"));
        g_dispatch_message_a = reinterpret_cast<void*>(GetProcAddress(user32, "DispatchMessageA"));
    }
    g_main_loop_slot.store(main_loop_slot);

    // On the window's own thread no message can reach the window between
    // these two calls. From another thread (window found after the fact) the
    // original procedure is stored first, so a message arriving in between
    // still reaches the game.
    const auto current = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC));
    g_original_wndproc.store(current);
    SetLastError(0);
    const LONG_PTR previous =
        SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&window_proc));
    if (previous == 0 && GetLastError() != 0) {
        log::error("Cannot subclass the game window (error {}); game-thread tasks and the "
                   "overlay menu are unavailable",
                   GetLastError());
        return;
    }
    if (reinterpret_cast<WNDPROC>(previous) != current) {
        g_original_wndproc.store(reinterpret_cast<WNDPROC>(previous));
    }
    g_window.store(window);
    log::info("Game window 0x{:X} attached on thread {}{}",
              reinterpret_cast<unsigned long long>(window), GetCurrentThreadId(),
              main_loop_slot != 0 ? "" : " (main message loop not identified)");
}

void* game_window() noexcept {
    return g_window.load(std::memory_order_acquire);
}

void begin_shutdown() noexcept {
    g_shutting_down.store(true);
}

SmlStatus add_panel(hooks::Owner owner, std::string_view plugin_name, const SmlHost* host,
                    const char* title, std::uint32_t imgui_version, const SmlUiLayout* layout,
                    SmlUiPanelDrawFn draw, void* user) {
    if (host == nullptr || title == nullptr || title[0] == '\0' || draw == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    if (layout != nullptr) {
        imgui_version = layout->imgui_version;
    }
    if (imgui_version != SML_IMGUI_VERSION || imgui_version != IMGUI_VERSION_NUM) {
        log::error("Overlay: '{}' panel '{}' was built for Dear ImGui {}; this loader has {}",
                   plugin_name, title, imgui_version, IMGUI_VERSION_NUM);
        return SML_UNSUPPORTED;
    }
    if (layout != nullptr && !layout_matches(*layout)) {
        log::error("Overlay: '{}' panel '{}' compiled Dear ImGui with a different imconfig.h "
                   "(ImGuiIO {} vs {} bytes, ImDrawIdx {} vs {}, ImWchar {} vs {})",
                   plugin_name, title, layout->io_size, sizeof(ImGuiIO), layout->draw_idx_size,
                   sizeof(ImDrawIdx), layout->wchar_size, sizeof(ImWchar));
        return SML_UNSUPPORTED;
    }

    auto panel = std::make_shared<Panel>();
    panel->owner = owner;
    panel->plugin = std::string(plugin_name);
    panel->title = title;
    panel->window_id = panel->title + "###" + panel->plugin;
    panel->host = host;
    panel->draw = draw;
    panel->user = user;

    {
        std::lock_guard lock(g_mutex);
        if (g_panels.size() >= kMaxPanels) {
            log::warn("Overlay: too many panels; '{}' of '{}' was not added", title, plugin_name);
            return SML_FAILED;
        }
        panel->slot = g_next_slot++;
        g_panels.push_back(panel);
    }
    log::info("Overlay: panel '{}' added by '{}'", title, plugin_name);
    return SML_OK;
}

SmlStatus imgui_context(void** context, SmlUiAllocFn* alloc, SmlUiFreeFn* free_fn, void** user) {
    if (is_disabled()) {
        return SML_UNSUPPORTED;
    }
    if (!g_imgui_ready.load(std::memory_order_acquire)) {
        return SML_NOT_INITIALIZED;
    }
    if (context == nullptr || alloc == nullptr || free_fn == nullptr || user == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    ImGuiContext* current = ImGui::GetCurrentContext();
    if (current == nullptr) {
        return SML_NOT_INITIALIZED;
    }
    ImGuiMemAllocFunc allocator = nullptr;
    ImGuiMemFreeFunc deallocator = nullptr;
    void* allocator_user = nullptr;
    ImGui::GetAllocatorFunctions(&allocator, &deallocator, &allocator_user);
    *context = current;
    *alloc = reinterpret_cast<SmlUiAllocFn>(allocator);
    *free_fn = reinterpret_cast<SmlUiFreeFn>(deallocator);
    *user = allocator_user;
    return SML_OK;
}

bool is_visible() noexcept {
    return menu_active();
}

SmlStatus queue_task(hooks::Owner owner, const SmlHost* host, SmlUiTaskFn fn, void* user) {
    if (fn == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    if (g_shutting_down.load(std::memory_order_acquire)) {
        return SML_FAILED;
    }
    const HWND window = g_window.load(std::memory_order_acquire);
    if (window == nullptr) {
        return SML_NOT_INITIALIZED;
    }
    {
        std::lock_guard lock(g_mutex);
        if (g_tasks.size() >= kMaxTasks) {
            return SML_FAILED;
        }
        g_tasks.push_back({owner, host, fn, user});
    }
    if (!post_task_message(window)) {
        // The window is gone: the task would never run. Hand it back.
        std::lock_guard lock(g_mutex);
        for (auto it = g_tasks.rbegin(); it != g_tasks.rend(); ++it) {
            if (it->owner == owner && it->fn == fn && it->user == user) {
                g_tasks.erase(std::next(it).base());
                break;
            }
        }
        return SML_FAILED;
    }
    return SML_OK;
}

void remove_owner(hooks::Owner owner) {
    std::lock_guard lock(g_mutex);
    g_panels.erase(std::remove_if(g_panels.begin(), g_panels.end(),
                                  [owner](const PanelPtr& panel) {
                                      return panel == nullptr || panel->owner == owner;
                                  }),
                   g_panels.end());
    g_tasks.erase(std::remove_if(g_tasks.begin(), g_tasks.end(),
                                 [owner](const Task& task) { return task.owner == owner; }),
                  g_tasks.end());
}

std::size_t panel_count(hooks::Owner owner) {
    std::lock_guard lock(g_mutex);
    return static_cast<std::size_t>(
        std::count_if(g_panels.begin(), g_panels.end(), [owner](const PanelPtr& panel) {
            return panel != nullptr && panel->owner == owner;
        }));
}

void set_fault_handler(FaultHandler handler) {
    std::lock_guard lock(g_mutex);
    g_fault_handler = std::move(handler);
}

} // namespace sml::overlay
