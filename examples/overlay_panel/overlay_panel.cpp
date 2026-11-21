// Example plugin that adds a panel to the loader's in-game menu.
//
// It shows the two rules for overlay panels:
//  1. the plugin compiles the same Dear ImGui core sources and imconfig.h as
//     the loader (thirdparty/imgui), which registration checks, and
//  2. the first draw call takes the loader's ImGui context and allocator
//     functions before using any ImGui function.

#include <sml/plugin_api.h>

#include <imgui.h>

static_assert(SML_IMGUI_VERSION == IMGUI_VERSION_NUM,
              "the example must use the Dear ImGui version vendored by the loader");

namespace {

const SmlHost* g_host = nullptr;
bool g_imgui_ready = false;
int g_clicks = 0;

bool ensure_imgui() {
    if (g_imgui_ready) {
        return true;
    }
    void* context = nullptr;
    SmlUiAllocFn alloc = nullptr;
    SmlUiFreeFn free_fn = nullptr;
    void* user = nullptr;
    if (g_host == nullptr ||
        g_host->ui_imgui_context(g_host, &context, &alloc, &free_fn, &user) != SML_OK) {
        return false;
    }
    ImGui::SetCurrentContext(static_cast<ImGuiContext*>(context));
    ImGui::SetAllocatorFunctions(alloc, free_fn, user);
    g_imgui_ready = true;
    return true;
}

// Called by the loader between ImGui::NewFrame and ImGui::Render, on the
// game's render thread. Only draw here; use host->run_on_game_thread for
// changes to game state.
void draw(const SmlHost* /*host*/, void* /*user*/) {
    if (!ensure_imgui()) {
        return;
    }
    ImGui::TextUnformatted("Hello from the overlay example.");
    ImGui::Text("Button clicks: %d", g_clicks);
    if (ImGui::Button("Click me")) {
        ++g_clicks;
    }
}

} // namespace

SML_EXPORT const SmlPluginInfo* sml_plugin_info(void) {
    static const SmlPluginInfo info = {
        SML_API_VERSION,
        "Overlay example",
        "1.0.0",
        "sow-modloader",
        "Example plugin: adds a panel to the loader's in-game menu",
    };
    return &info;
}

SML_EXPORT bool sml_plugin_load(const SmlHost* host) {
    g_host = host;
    if (!SML_HOST_HAS(host, ui_register_panel)) {
        host->log(host, SML_LOG_WARN, "This loader does not provide overlay panels");
        return false;
    }
    // API 3 loaders also check the ImGui type layout; older ones only the
    // version.
    static const SmlUiLayout layout = SML_UI_LAYOUT_INIT;
    const SmlStatus status =
        SML_HOST_HAS(host, ui_register_panel_ex)
            ? host->ui_register_panel_ex(host, "Overlay example", &layout, &draw, nullptr)
            : host->ui_register_panel(host, "Overlay example", SML_IMGUI_VERSION, &draw, nullptr);
    if (status != SML_OK) {
        host->log(host, SML_LOG_ERROR, "Could not register the panel (status %d)",
                  static_cast<int>(status));
        return false;
    }
    return true;
}
