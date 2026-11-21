function(sml_add_test name)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS;ARGS" ${ARGN})
    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE sml_warnings ${ARG_LIBS})
    set_target_properties(${name} PROPERTIES FOLDER tests)
    add_test(NAME ${name} COMMAND ${name} ${ARG_ARGS})
endfunction()

# A proxy forwarding to ucrtbase.dll, used to test the export resolver with
# floating point and four-argument functions and with missing exports.
add_library(sml_test_proxy SHARED)
sml_add_proxy(sml_test_proxy
    LIBRARY sml_test_proxy
    SYSTEM_DLL ucrtbase.dll
    EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/test_proxy.exports")
target_link_libraries(sml_test_proxy PRIVATE sml_warnings)
set_target_properties(sml_test_proxy PROPERTIES FOLDER tests)

sml_add_test(proxy_test
    SOURCES proxy_test.cpp
    ARGS "$<TARGET_FILE:sml_loader>" "$<TARGET_FILE:sml_test_proxy>")
add_dependencies(proxy_test sml_loader sml_test_proxy)

sml_add_test(config_test SOURCES config_test.cpp LIBS sml_core)
sml_add_test(log_test SOURCES log_test.cpp LIBS sml_core)
sml_add_test(pattern_test SOURCES pattern_test.cpp LIBS sml_core)
sml_add_test(hooks_test SOURCES hooks_test.cpp LIBS sml_core minhook)
sml_add_test(ready_gate_test SOURCES ready_gate_test.cpp LIBS sml_core)
sml_add_test(code_check_test SOURCES code_check_test.cpp LIBS sml_core)
sml_add_test(overlay_test SOURCES overlay_test.cpp LIBS sml_core imgui_core)
sml_add_test(guard_test SOURCES guard_test.cpp LIBS sml_core)

# Test plugins, all written to one directory the plugin manager test reads.
set(test_plugin_dir "${CMAKE_BINARY_DIR}/test_plugins/$<CONFIG>")
function(sml_add_test_plugin name source)
    add_library(${name} SHARED ${source})
    target_link_libraries(${name} PRIVATE sml_api sml_warnings)
    target_compile_definitions(${name} PRIVATE ${ARGN})
    set_target_properties(${name} PROPERTIES
        FOLDER tests/plugins
        RUNTIME_OUTPUT_DIRECTORY "${test_plugin_dir}")
endfunction()

sml_add_test_plugin(valid_plugin plugins/valid_plugin.cpp)
sml_add_test_plugin(no_exports plugins/broken_plugins.cpp SML_TEST_VARIANT=1)
sml_add_test_plugin(future_api plugins/broken_plugins.cpp SML_TEST_VARIANT=2)
sml_add_test_plugin(refuses plugins/broken_plugins.cpp SML_TEST_VARIANT=3)
sml_add_test_plugin(crashes_on_load plugins/broken_plugins.cpp SML_TEST_VARIANT=4)
sml_add_test_plugin(crashes_on_event plugins/broken_plugins.cpp SML_TEST_VARIANT=5)
sml_add_test_plugin(hangs_on_shutdown plugins/broken_plugins.cpp SML_TEST_VARIANT=6)
sml_add_test_plugin(hooks_then_refuses plugins/broken_plugins.cpp SML_TEST_VARIANT=7)
sml_add_test_plugin(throws_on_event plugins/broken_plugins.cpp SML_TEST_VARIANT=8)
sml_add_test_plugin(crashes_in_dllmain plugins/broken_plugins.cpp SML_TEST_VARIANT=9)
sml_add_test_plugin(panel_then_refuses plugins/broken_plugins.cpp SML_TEST_VARIANT=10)
sml_add_test_plugin(logs_forever plugins/broken_plugins.cpp SML_TEST_VARIANT=11)

sml_add_test(plugin_manager_test
    SOURCES plugin_manager_test.cpp
    LIBS sml_core
    ARGS "${test_plugin_dir}")
add_dependencies(plugin_manager_test
    valid_plugin no_exports future_api refuses crashes_on_load crashes_on_event hooks_then_refuses
    throws_on_event crashes_in_dllmain panel_then_refuses)

sml_add_test(loader_test
    SOURCES loader_test.cpp
    ARGS "$<TARGET_FILE:sml_loader>" "${test_plugin_dir}")
add_dependencies(loader_test sml_loader valid_plugin hangs_on_shutdown logs_forever)
