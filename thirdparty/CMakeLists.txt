# MinHook: built as a static library from the vendored sources.
add_library(minhook STATIC
    minhook/src/buffer.c
    minhook/src/hook.c
    minhook/src/trampoline.c
    minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC minhook/include)
target_compile_options(minhook PRIVATE /W0)
set_target_properties(minhook PROPERTIES FOLDER thirdparty)
