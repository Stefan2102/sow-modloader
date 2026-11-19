// Checks the overlay's settings parser and its refusal of a panel built
// against another Dear ImGui version. The Direct3D path is not touched.

#include "check.h"
#include "overlay.h"

#include <sml/plugin_api.h>

#include <windows.h>

namespace {

void draw(const SmlHost* /*host*/, void* /*user*/) {}

} // namespace

int wmain() {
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

    SmlHost host{};
    SML_CHECK(sml::overlay::add_panel(1, "overlay_test", &host, "Test panel",
                                      SML_IMGUI_VERSION, &draw, nullptr) == SML_OK);
    SML_CHECK(sml::overlay::add_panel(2, "overlay_test", &host, "Wrong ImGui",
                                      SML_IMGUI_VERSION - 1, &draw, nullptr) ==
              SML_UNSUPPORTED);
    sml::overlay::remove_owner(1);

    return sml::test::finish();
}
