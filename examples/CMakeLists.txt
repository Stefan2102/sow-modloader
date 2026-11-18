# Example plugins. They are not installed by default; install them with
#   cmake --install build --config Release --prefix "<game>/x64" --component examples
add_library(hello_plugin SHARED hello_plugin/hello_plugin.cpp)
target_link_libraries(hello_plugin PRIVATE sml_api sml_warnings)
set_target_properties(hello_plugin PROPERTIES FOLDER examples)

install(TARGETS hello_plugin
    RUNTIME DESTINATION mods/hello_plugin
    COMPONENT examples
    EXCLUDE_FROM_ALL)
