# Example plugins. They are not installed by default; install them with
#   cmake --install build --config Release --prefix "<game>/x64" --component examples
# Installed plugins use hyphenated names: mods/<name>/<name>.dll.
add_library(hello_plugin SHARED hello_plugin/hello_plugin.cpp)
target_link_libraries(hello_plugin PRIVATE sml_api sml_warnings)
set_target_properties(hello_plugin PROPERTIES FOLDER examples OUTPUT_NAME hello-plugin)

install(TARGETS hello_plugin
    RUNTIME DESTINATION mods/hello-plugin
    COMPONENT examples
    EXCLUDE_FROM_ALL)

# Draws a panel in the loader's overlay. It compiles the Dear ImGui core into
# its own DLL, as every panel plugin does.
add_library(overlay_panel SHARED overlay_panel/overlay_panel.cpp)
target_link_libraries(overlay_panel PRIVATE sml_api sml_warnings imgui_core)
set_target_properties(overlay_panel PROPERTIES FOLDER examples OUTPUT_NAME overlay-panel)

install(TARGETS overlay_panel
    RUNTIME DESTINATION mods/overlay-panel
    COMPONENT examples
    EXCLUDE_FROM_ALL)
