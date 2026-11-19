#include "overlay.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <dxgi1_4.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "log.h"
#include "text.h"

// imgui_impl_win32.h leaves this declaration commented out on purpose: it
// would pull <windows.h> into every translation unit that includes it.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT message,
                                                             WPARAM wparam, LPARAM lparam);

static_assert(SML_IMGUI_VERSION == IMGUI_VERSION_NUM,
              "plugin_api.h and the vendored Dear ImGui disagree on the version");

namespace sml::overlay {

namespace {

constexpr UINT kTaskMessage = WM_APP + 0x51;
constexpr std::size_t kMaxPanels = 64;
constexpr std::size_t kMaxTasks = 256;
constexpr std::size_t kMaxInputMessages = 128;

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

struct InputMessage {
    HWND window = nullptr;
    UINT message = 0;
    WPARAM wparam = 0;
    LPARAM lparam = 0;
};

struct FaultInfo {
    unsigned long code = 0;
    bool caught_by_cpp = false;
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
std::vector<InputMessage> g_input;
FaultHandler g_fault_handler;
int g_next_slot = 0;
std::string g_selected_panel_id;
const ImVec4 g_accent(0.84f, 0.69f, 0.28f, 1.00f);

std::atomic<int> g_state{static_cast<int>(State::NotStarted)};
std::atomic<bool> g_visible{false};
std::atomic<bool> g_task_posted{false};
std::atomic<bool> g_imgui_ready{false};
std::atomic<HWND> g_window{nullptr};

unsigned int g_toggle_key = VK_INSERT;
int g_cursor_calls = 0; // balanced on close so the game's counter is restored

// Window thread only, after the swap chain is bound.
WNDPROC g_original_wndproc = nullptr;

// Render thread only.
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapchain = nullptr;
ID3D11RenderTargetView* g_render_target = nullptr;
bool g_draw_failed = false;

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

// --- Crash guards -------------------------------------------------------------
// The __try wrappers must not contain objects with destructors, so the C++
// exception handling lives in a separate function.

bool call_panel_cpp(SmlUiPanelDrawFn draw, const SmlHost* host, void* user) {
    try {
        draw(host, user);
        return true;
    } catch (...) {
        return false;
    }
}

bool guarded_panel(SmlUiPanelDrawFn draw, const SmlHost* host, void* user, FaultInfo& fault) {
    __try {
        if (!call_panel_cpp(draw, host, user)) {
            fault.caught_by_cpp = true;
            return false;
        }
        return true;
    } __except (fault.code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool call_task_cpp(SmlUiTaskFn fn, const SmlHost* host, void* user) {
    try {
        fn(host, user);
        return true;
    } catch (...) {
        return false;
    }
}

bool guarded_task(SmlUiTaskFn fn, const SmlHost* host, void* user, FaultInfo& fault) {
    __try {
        if (!call_task_cpp(fn, host, user)) {
            fault.caught_by_cpp = true;
            return false;
        }
        return true;
    } __except (fault.code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void report_fault(hooks::Owner owner, const FaultInfo& fault, const char* what) {
    if (fault.caught_by_cpp) {
        log::error("Overlay: {} of plugin owner {} threw an exception", what, owner);
    } else {
        log::error("Overlay: {} of plugin owner {} crashed with exception 0x{:08X}", what, owner,
                   static_cast<unsigned long>(fault.code));
    }
    // Stop drawing or running this plugin's callbacks immediately, so a
    // faulted panel cannot fault again on the next frame. Hook removal is the
    // handler's job; it may defer it to the game thread.
    remove_owner(owner);
    FaultHandler handler;
    {
        std::lock_guard lock(g_mutex);
        handler = g_fault_handler;
    }
    if (handler) {
        handler(owner, fault.code);
    }
}

// --- Input and cursor ---------------------------------------------------------

bool is_imgui_message(UINT message) noexcept {
    switch (message) {
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_CHAR:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_SYSCHAR:
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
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
    case WM_ACTIVATE:
    case WM_ACTIVATEAPP:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_INPUTLANGCHANGE:
        return true;
    default:
        return false;
    }
}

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

void set_visible(bool visible) {
    if (g_visible.exchange(visible) == visible) {
        return;
    }
    if (visible) {
        while (ShowCursor(TRUE) < 0) {
            ++g_cursor_calls;
        }
        ++g_cursor_calls;
        ClipCursor(nullptr);
        log::info("Overlay: menu opened");
    } else {
        while (g_cursor_calls > 0) {
            ShowCursor(FALSE);
            --g_cursor_calls;
        }
        {
            std::lock_guard lock(g_mutex);
            g_input.clear();
        }
        log::info("Overlay: menu closed");
    }
}

void queue_input(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    try {
        std::lock_guard lock(g_mutex);
        if (g_input.size() >= kMaxInputMessages) {
            return;
        }
        g_input.push_back({window, message, wparam, lparam});
    } catch (...) {
        // Losing an input message is better than failing the game's WndProc.
    }
}

void drain_input() {
    std::vector<InputMessage> messages;
    {
        std::lock_guard lock(g_mutex);
        messages.swap(g_input);
    }
    for (const InputMessage& message : messages) {
        ImGui_ImplWin32_WndProcHandler(message.window, message.message, message.wparam,
                                       message.lparam);
    }
}

// --- Task queue ---------------------------------------------------------------

void post_task_message(HWND window) {
    bool expected = false;
    if (window != nullptr && g_task_posted.compare_exchange_strong(expected, true)) {
        if (!PostMessageW(window, kTaskMessage, 0, 0)) {
            g_task_posted.store(false);
        }
    }
}

void drain_tasks_impl() {
    std::vector<Task> tasks;
    {
        std::lock_guard lock(g_mutex);
        tasks.swap(g_tasks);
        g_task_posted.store(false);
    }

    std::vector<std::pair<hooks::Owner, FaultInfo>> faults;
    for (const Task& task : tasks) {
        FaultInfo fault;
        if (!guarded_task(task.fn, task.host, task.user, fault)) {
            faults.push_back({task.owner, fault});
        }
    }

    bool more = false;
    {
        std::lock_guard lock(g_mutex);
        more = !g_tasks.empty();
    }
    if (more) {
        g_task_posted.store(false);
        post_task_message(g_window.load());
    }

    for (const auto& [owner, fault] : faults) {
        report_fault(owner, fault, "task");
    }
}

void drain_tasks() {
    try {
        drain_tasks_impl();
    } catch (...) {
        // A bad allocation here must not escape into the game's message loop.
    }
}

// --- Panels -------------------------------------------------------------------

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

    if (!ImGui::Begin("Sow Modloader", nullptr, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    ImGui::TextColored(g_accent, "SOW MODLOADER");
    ImGui::SameLine();
    ImGui::TextDisabled("plugin overlay");
    const char* hint = "Insert closes the menu";
    const float hint_width = ImGui::CalcTextSize(hint).x;
    const float hint_space = ImGui::GetContentRegionAvail().x - hint_width;
    ImGui::SameLine(ImGui::GetCursorPosX() + std::max(0.0f, hint_space));
    ImGui::TextDisabled("%s", hint);
    ImGui::Separator();

    const float footer_height = ImGui::GetTextLineHeightWithSpacing() + 4.0f;
    const float body_height = std::max(0.0f, ImGui::GetContentRegionAvail().y - footer_height);

    std::vector<std::pair<hooks::Owner, FaultInfo>> faults;

    if (panels.size() > 1) {
        ImGui::BeginChild("##nav", ImVec2(205.0f, body_height), true);
        ImGui::TextDisabled("PANELS");
        ImGui::Spacing();
        for (std::size_t i = 0; i < panels.size(); ++i) {
            const bool is_selected = panels[i] == selected;
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::Selectable(panels[i]->title.c_str(), is_selected, ImGuiSelectableFlags_None,
                                  ImVec2(0.0f, 28.0f))) {
                selected = panels[i];
                g_selected_panel_id = selected->window_id;
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::SameLine();
    }

    ImGui::BeginChild("##content", ImVec2(0.0f, body_height), false);
    if (selected) {
        FaultInfo fault;
        if (!guarded_panel(selected->draw, selected->host, selected->user, fault)) {
            faults.push_back({selected->owner, fault});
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

    for (const auto& [owner, fault] : faults) {
        report_fault(owner, fault, "panel");
    }
}

// --- Direct3D -----------------------------------------------------------------

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);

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

void setup_style(HWND window) {
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark();

    const ImVec4 accent(0.84f, 0.69f, 0.28f, 1.00f);

    style.WindowPadding = ImVec2(14.0f, 12.0f);
    style.FramePadding = ImVec2(9.0f, 5.0f);
    style.CellPadding = ImVec2(7.0f, 5.0f);
    style.ItemSpacing = ImVec2(9.0f, 7.0f);
    style.ItemInnerSpacing = ImVec2(5.0f, 5.0f);
    style.IndentSpacing = 18.0f;
    style.ScrollbarSize = 13.0f;
    style.GrabMinSize = 9.0f;
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.TabBorderSize = 0.0f;
    style.TabBarBorderSize = 1.0f;
    style.WindowRounding = 7.0f;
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
    c[ImGuiCol_Text] = ImVec4(0.84f, 0.87f, 0.91f, 1.00f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.48f, 0.53f, 0.60f, 1.00f);
    c[ImGuiCol_WindowBg] = ImVec4(0.055f, 0.067f, 0.086f, 0.99f);
    c[ImGuiCol_ChildBg] = ImVec4(0.075f, 0.090f, 0.112f, 1.00f);
    c[ImGuiCol_PopupBg] = ImVec4(0.070f, 0.085f, 0.105f, 0.99f);
    c[ImGuiCol_Border] = ImVec4(0.16f, 0.19f, 0.23f, 1.00f);
    c[ImGuiCol_FrameBg] = ImVec4(0.10f, 0.12f, 0.15f, 1.00f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.15f, 0.18f, 0.22f, 1.00f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.20f, 0.24f, 0.29f, 1.00f);
    c[ImGuiCol_TitleBg] = ImVec4(0.04f, 0.05f, 0.07f, 1.00f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.07f, 0.09f, 0.12f, 1.00f);
    c[ImGuiCol_MenuBarBg] = ImVec4(0.06f, 0.075f, 0.095f, 1.00f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0.05f, 0.06f, 0.08f, 1.00f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.23f, 0.27f, 0.32f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.30f, 0.35f, 0.41f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.36f, 0.42f, 0.49f, 1.00f);
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.95f, 0.80f, 0.38f, 1.00f);
    c[ImGuiCol_Button] = ImVec4(0.12f, 0.145f, 0.18f, 1.00f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.18f, 0.22f, 0.27f, 1.00f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.24f, 0.29f, 0.35f, 1.00f);
    c[ImGuiCol_Header] = ImVec4(accent.x, accent.y, accent.z, 0.16f);
    c[ImGuiCol_HeaderHovered] = ImVec4(accent.x, accent.y, accent.z, 0.26f);
    c[ImGuiCol_HeaderActive] = ImVec4(accent.x, accent.y, accent.z, 0.36f);
    c[ImGuiCol_Separator] = ImVec4(0.16f, 0.19f, 0.23f, 1.00f);
    c[ImGuiCol_SeparatorHovered] = ImVec4(accent.x, accent.y, accent.z, 0.40f);
    c[ImGuiCol_SeparatorActive] = ImVec4(accent.x, accent.y, accent.z, 0.60f);
    c[ImGuiCol_ResizeGrip] = ImVec4(accent.x, accent.y, accent.z, 0.10f);
    c[ImGuiCol_ResizeGripHovered] = ImVec4(accent.x, accent.y, accent.z, 0.35f);
    c[ImGuiCol_ResizeGripActive] = ImVec4(accent.x, accent.y, accent.z, 0.60f);
    c[ImGuiCol_Tab] = ImVec4(0.09f, 0.11f, 0.14f, 1.00f);
    c[ImGuiCol_TabHovered] = ImVec4(accent.x, accent.y, accent.z, 0.30f);
    c[ImGuiCol_TabSelected] = ImVec4(0.16f, 0.14f, 0.08f, 1.00f);
    c[ImGuiCol_TabSelectedOverline] = accent;
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_Tab];
    c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
    c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(accent.x, accent.y, accent.z, 0.50f);
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.09f, 0.11f, 0.14f, 1.00f);
    c[ImGuiCol_TableBorderStrong] = ImVec4(0.18f, 0.21f, 0.25f, 1.00f);
    c[ImGuiCol_TableBorderLight] = ImVec4(0.13f, 0.16f, 0.19f, 1.00f);
    c[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.025f);
    c[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.25f);
    c[ImGuiCol_NavCursor] = accent;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.55f);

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
    DXGI_SWAP_CHAIN_DESC description{};
    if (FAILED(swap_chain->GetDesc(&description)) || description.OutputWindow == nullptr) {
        return false;
    }
    if (!acquire_swapchain(swap_chain)) {
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    setup_style(description.OutputWindow);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // keep the game folder clean
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui_ImplWin32_Init(description.OutputWindow);
    if (!ImGui_ImplDX11_Init(g_device, g_context)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    HWND window = description.OutputWindow;
    SetLastError(0);
    const LONG_PTR previous =
        SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&window_proc));
    if (previous == 0 && GetLastError() != 0) {
        log::error("Overlay: cannot subclass the game window (error {})", GetLastError());
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }
    g_original_wndproc = reinterpret_cast<WNDPROC>(previous);
    g_window.store(window);
    g_imgui_ready.store(true);
    log::info("Overlay: ready on window 0x{:X}", reinterpret_cast<unsigned long long>(window));
    post_task_message(window); // run anything queued before the window was known
    return true;
}

void frame(IDXGISwapChain* swap_chain) {
    if (!g_imgui_ready.load()) {
        if (g_draw_failed || !is_running()) {
            return;
        }
        if (!initialize_imgui(swap_chain)) {
            g_draw_failed = true;
            log::error("Overlay: cannot initialise the Direct3D 11 overlay");
            return;
        }
    }
    if (swap_chain != g_swapchain) {
        // The game replaced its swap chain. Rebuild what is tied to the old
        // one; the ImGui context itself stays.
        if (!acquire_swapchain(swap_chain)) {
            g_draw_failed = true;
            log::error("Overlay: cannot bind the game's new swap chain");
            return;
        }
    }
    if (!g_visible.load(std::memory_order_acquire)) {
        return;
    }
    if (g_render_target == nullptr && !create_render_target(swap_chain)) {
        return;
    }

    ClipCursor(nullptr); // the game may have confined the mouse to its view

    drain_input();
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    draw_panels();
    ImGui::Render();
    g_context->OMSetRenderTargets(1, &g_render_target, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

bool run_frame(IDXGISwapChain* swap_chain) {
    try {
        frame(swap_chain);
        return true;
    } catch (...) {
        return false;
    }
}

bool guarded_frame(IDXGISwapChain* swap_chain) {
    __try {
        return run_frame(swap_chain);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void on_frame_fault() {
    if (!g_draw_failed) {
        g_draw_failed = true;
        g_imgui_ready.store(false);
        log::error("Overlay: drawing crashed; the overlay stays disabled for this run");
    }
}

HRESULT STDMETHODCALLTYPE present_detour(IDXGISwapChain* swap_chain, UINT sync_interval,
                                         UINT flags) {
    if (!guarded_frame(swap_chain)) {
        on_frame_fault();
    }
    return g_present_original(swap_chain, sync_interval, flags);
}

HRESULT STDMETHODCALLTYPE present1_detour(IDXGISwapChain1* swap_chain, UINT sync_interval,
                                          UINT flags,
                                          const DXGI_PRESENT_PARAMETERS* parameters) {
    if (!guarded_frame(reinterpret_cast<IDXGISwapChain*>(swap_chain))) {
        on_frame_fault();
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

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == kTaskMessage) {
        drain_tasks();
        return 0;
    }
    if (message == WM_KEYDOWN && g_toggle_key != 0 &&
        static_cast<unsigned int>(wparam) == g_toggle_key && (lparam & 0x40000000) == 0) {
        set_visible(!g_visible.load());
        return 0;
    }
    if (g_visible.load(std::memory_order_acquire)) {
        if (message == WM_SETCURSOR) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        if (is_imgui_message(message)) {
            queue_input(window, message, wparam, lparam);
        }
        if (is_game_input(message)) {
            return 0;
        }
    }
    if (g_original_wndproc != nullptr) {
        return CallWindowProcW(g_original_wndproc, window, message, wparam, lparam);
    }
    return DefWindowProcW(window, message, wparam, lparam);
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

bool create_dummy_surface(DummySurface& surface) {
    surface.window = CreateWindowExW(0, L"STATIC", L"sow-modloader overlay", WS_OVERLAPPED, 0, 0,
                                     1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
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
    g_toggle_key = settings.toggle_key != 0 ? settings.toggle_key : VK_INSERT;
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
    log::info("Overlay: waiting for the game's first frame (toggle key 0x{:X})", g_toggle_key);
}

SmlStatus add_panel(hooks::Owner owner, std::string_view plugin_name, const SmlHost* host,
                    const char* title, std::uint32_t imgui_version, SmlUiPanelDrawFn draw,
                    void* user) {
    if (host == nullptr || title == nullptr || title[0] == '\0' || draw == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    if (imgui_version != SML_IMGUI_VERSION || imgui_version != IMGUI_VERSION_NUM) {
        log::error("Overlay: '{}' panel '{}' was built for Dear ImGui {}; this loader has {}",
                   plugin_name, title, imgui_version, IMGUI_VERSION_NUM);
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

SmlStatus queue_task(hooks::Owner owner, const SmlHost* host, SmlUiTaskFn fn, void* user) {
    if (fn == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    if (is_disabled()) {
        return SML_UNSUPPORTED;
    }
    if (g_state.load(std::memory_order_acquire) == static_cast<int>(State::NotStarted)) {
        return SML_NOT_INITIALIZED;
    }

    {
        std::lock_guard lock(g_mutex);
        if (g_tasks.size() >= kMaxTasks) {
            return SML_FAILED;
        }
        g_tasks.push_back({owner, host, fn, user});
    }
    post_task_message(g_window.load(std::memory_order_acquire));
    return SML_OK;
}

void remove_owner(hooks::Owner owner) {
    {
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
}

void set_fault_handler(FaultHandler handler) {
    std::lock_guard lock(g_mutex);
    g_fault_handler = std::move(handler);
}

} // namespace sml::overlay
