enable_language(ASM_MASM)

# Public plugin API: the only header plugins need.
add_library(sml_api INTERFACE)
target_include_directories(sml_api INTERFACE "${PROJECT_SOURCE_DIR}/include")

# Loader services and plugin management. Built as a static library so unit
# tests link exactly the code that runs in the game.
add_library(sml_core STATIC
    src/code_check.cpp
    src/code_check.h
    src/config.cpp
    src/config.h
    src/guard.cpp
    src/guard.h
    src/hooks.cpp
    src/hooks.h
    src/host_api.cpp
    src/host_api.h
    src/log.cpp
    src/log.h
    src/module.cpp
    src/module.h
    src/overlay.cpp
    src/overlay.h
    src/paths.cpp
    src/paths.h
    src/pattern.cpp
    src/pattern.h
    src/plugin_manager.cpp
    src/plugin_manager.h
    src/ready_gate.cpp
    src/ready_gate.h
    src/text.cpp
    src/text.h)
target_include_directories(sml_core PUBLIC src)
target_link_libraries(sml_core PUBLIC sml_api sml_warnings PRIVATE minhook imgui)
target_link_libraries(sml_core PRIVATE d3d11 dxgi)
target_compile_definitions(sml_core PRIVATE
    SML_LOADER_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    SML_LOADER_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    SML_LOADER_VERSION_PATCH=${PROJECT_VERSION_PATCH})

include(proxy/gen_proxy.cmake)

# The loader is deployed as winhttp.dll next to ShadowOfWar.exe. The game
# imports winhttp.dll statically and it is not a KnownDLL, so Windows loads
# this copy from the application directory.
add_library(sml_loader SHARED
    src/dllmain.cpp
    src/loader.cpp
    src/loader.h)
sml_add_proxy(sml_loader
    LIBRARY winhttp
    SYSTEM_DLL winhttp.dll
    EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/proxy/winhttp.exports")
target_link_libraries(sml_loader PRIVATE sml_core version)
set_target_properties(sml_loader PROPERTIES OUTPUT_NAME winhttp)

install(TARGETS sml_loader RUNTIME DESTINATION . COMPONENT loader)
install(DIRECTORY DESTINATION mods COMPONENT loader)
