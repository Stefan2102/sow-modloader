# MinHook: built as a static library from the vendored sources.
add_library(minhook STATIC
    minhook/src/buffer.c
    minhook/src/hook.c
    minhook/src/trampoline.c
    minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC minhook/include)
target_compile_options(minhook PRIVATE /W0)
set_target_properties(minhook PROPERTIES FOLDER thirdparty)

# Dear ImGui core. Plugins compile these same sources (not the backends) into
# their own DLL; the loader draws the overlay with the DirectX 11 and Win32
# backends below.
add_library(imgui_core STATIC
    imgui/imgui.cpp
    imgui/imgui_demo.cpp
    imgui/imgui_draw.cpp
    imgui/imgui_tables.cpp
    imgui/imgui_widgets.cpp)
target_include_directories(imgui_core PUBLIC imgui)
target_compile_options(imgui_core PRIVATE /W0)
set_target_properties(imgui_core PROPERTIES FOLDER thirdparty)

add_library(imgui STATIC
    imgui/backends/imgui_impl_dx11.cpp
    imgui/backends/imgui_impl_win32.cpp)
target_link_libraries(imgui PUBLIC imgui_core PRIVATE d3d11 dxgi)
target_include_directories(imgui PUBLIC imgui/backends)
target_compile_options(imgui PRIVATE /W0)
set_target_properties(imgui PROPERTIES FOLDER thirdparty)
