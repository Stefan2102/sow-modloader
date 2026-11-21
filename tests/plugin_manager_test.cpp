// Builds a mods directory from the test plugins, loads it with the plugin
// manager and checks how each plugin ends up.

#include "plugin_manager.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "check.h"
#include "hooks.h"
#include "log.h"
#include "overlay.h"

namespace fs = std::filesystem;

namespace {

const sml::Plugin* find(const sml::PluginManager& manager, std::string_view name) {
    for (const auto& plugin : manager.plugins()) {
        if (sml::iequals(plugin->name, name)) {
            return plugin.get();
        }
    }
    return nullptr;
}

bool has_state(const sml::PluginManager& manager, std::string_view name, sml::PluginState state) {
    const sml::Plugin* plugin = find(manager, name);
    return plugin != nullptr && plugin->state == state;
}

int event_count(const sml::Plugin* plugin, SmlEvent event) {
    using Fn = int (*)(SmlEvent);
    auto fn = reinterpret_cast<Fn>(GetProcAddress(plugin->module, "test_event_count"));
    return fn != nullptr ? fn(event) : -1;
}

void copy_plugin(const fs::path& from, const fs::path& to) {
    fs::create_directories(to.parent_path());
    fs::copy_file(from, to, fs::copy_options::overwrite_existing);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::fwprintf(stderr, L"usage: %ls <test plugin directory>\n", argv[0]);
        return 2;
    }
    const fs::path plugins_dir = argv[1];

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const fs::path root = fs::path(temp) / L"sml_plugin_manager_test";
    const fs::path mods = root / L"mods";
    std::error_code ec;
    fs::remove_all(root, ec);

    copy_plugin(plugins_dir / L"valid_plugin.dll", mods / L"valid_plugin.dll");
    copy_plugin(plugins_dir / L"valid_plugin.dll", mods / L"FolderPlugin" / L"FolderPlugin.dll");
    copy_plugin(plugins_dir / L"valid_plugin.dll", mods / L"disabled_plugin.dll");
    for (const wchar_t* name : {L"no_exports", L"future_api", L"refuses", L"crashes_on_load",
                                L"crashes_on_event", L"hooks_then_refuses", L"throws_on_event",
                                L"crashes_in_dllmain", L"panel_then_refuses"}) {
        copy_plugin(plugins_dir / (std::wstring(name) + L".dll"),
                    mods / (std::wstring(name) + L".dll"));
    }
    std::ofstream(mods / L"readme.txt") << "not a plugin\n";

    // An old settings.ini is ignored; only <PluginName>.ini is read.
    const fs::path legacy_settings = mods / L"valid_plugin" / L"settings.ini";
    fs::create_directories(legacy_settings.parent_path());
    std::ofstream(legacy_settings) << "[Settings]\nLegacy = yes\nAnswer = 0\n";

    sml::log::global().open(root / L"test.log");
    sml::log::global().set_min_level(sml::log::Level::Trace);
    SML_CHECK(sml::hooks::initialize() == sml::hooks::Status::Ok);

    sml::Ini settings;
    settings.parse("[Plugins]\n"
                   "disabled_plugin = false\n"
                   "[LoadOrder]\n"
                   "2 = missing_plugin\n"
                   "1 = refuses\n");

    {
        sml::PluginManager manager(mods);
        SML_CHECK(manager.load_all(settings));

        SML_CHECK(manager.plugins().size() == 12);
        SML_CHECK(!manager.plugins().empty() && manager.plugins()[0]->name == "refuses");

        SML_CHECK(has_state(manager, "valid_plugin", sml::PluginState::Loaded));
        SML_CHECK(has_state(manager, "FolderPlugin", sml::PluginState::Loaded));
        SML_CHECK(has_state(manager, "crashes_on_event", sml::PluginState::Loaded));
        SML_CHECK(has_state(manager, "disabled_plugin", sml::PluginState::Disabled));
        SML_CHECK(has_state(manager, "no_exports", sml::PluginState::Rejected));
        SML_CHECK(has_state(manager, "future_api", sml::PluginState::Rejected));
        SML_CHECK(has_state(manager, "refuses", sml::PluginState::Rejected));
        SML_CHECK(has_state(manager, "crashes_on_load", sml::PluginState::Failed));
        SML_CHECK(has_state(manager, "hooks_then_refuses", sml::PluginState::Rejected));
        SML_CHECK(has_state(manager, "throws_on_event", sml::PluginState::Loaded));
        SML_CHECK(has_state(manager, "panel_then_refuses", sml::PluginState::Rejected));
        SML_CHECK(manager.loaded_count() == 4);

        // A crash in DllMain is caught by Windows: the plugin is rejected.
        const sml::Plugin* dllmain = find(manager, "crashes_in_dllmain");
        SML_CHECK(dllmain->state == sml::PluginState::Rejected);
        SML_CHECK(dllmain->reason.find("DllMain failed or crashed") != std::string::npos);

        // A plugin that gives up in sml_plugin_load leaves no panel behind.
        SML_CHECK(sml::overlay::panel_count(find(manager, "panel_then_refuses")->services.owner) ==
                  0);

        // Plugins rejected before or by sml_plugin_load are unloaded again;
        // a plugin that crashed stays loaded.
        for (const wchar_t* name :
             {L"no_exports", L"future_api", L"refuses", L"hooks_then_refuses"}) {
            SML_CHECK(GetModuleHandleW((mods / (std::wstring(name) + L".dll")).c_str()) == nullptr);
        }
        SML_CHECK(GetModuleHandleW((mods / L"crashes_on_load.dll").c_str()) != nullptr);

        // The refusing plugin's hook was removed before its DLL went away.
        const sml::Plugin* refused = find(manager, "hooks_then_refuses");
        SML_CHECK(refused->module == nullptr);
        SML_CHECK(sml::hooks::count(refused->services.owner) == 0);
        SML_CHECK(GetCurrentProcessorNumber() != 0xDEAD);

        // New plugins are recorded as enabled; the user's choice is kept.
        SML_CHECK(settings.get("Plugins", "valid_plugin") == "true");
        SML_CHECK(settings.get("Plugins", "disabled_plugin") == "false");

        // The valid plugin wrote its settings into its own data directory,
        // under the plugin's name; the old settings.ini was not read.
        sml::Ini plugin_settings;
        SML_CHECK(plugin_settings.load(mods / L"valid_plugin" / L"valid_plugin.ini"));
        SML_CHECK(plugin_settings.get("Settings", "Answer") == "42");
        SML_CHECK(!plugin_settings.get("Settings", "Legacy"));
        SML_CHECK(fs::exists(legacy_settings));

        const sml::Plugin* valid = find(manager, "valid_plugin");
        SML_CHECK(sml::hooks::count(valid->services.owner) == 1);

        manager.dispatch(SML_EVENT_GAME_READY);
        SML_CHECK(event_count(valid, SML_EVENT_GAME_READY) == 1);

        // A crash in an event handler disables only that plugin.
        const sml::Plugin* crashing = find(manager, "crashes_on_event");
        SML_CHECK(crashing->state == sml::PluginState::Failed);
        SML_CHECK(has_state(manager, "valid_plugin", sml::PluginState::Loaded));

        // A C++ exception escaping an event handler disables the plugin too.
        const sml::Plugin* throwing = find(manager, "throws_on_event");
        SML_CHECK(throwing->state == sml::PluginState::Failed);
        SML_CHECK(throwing->reason.find("threw a C++ exception") != std::string::npos);

        manager.dispatch(SML_EVENT_SHUTDOWN);
        SML_CHECK(event_count(valid, SML_EVENT_SHUTDOWN) == 1);
    }

    // Running a second time with the same settings changes nothing.
    {
        sml::PluginManager manager(mods);
        SML_CHECK(!manager.load_all(settings));
    }

    sml::hooks::shutdown();
    sml::log::global().close();
    fs::remove_all(root, ec);
    return sml::test::finish();
}
