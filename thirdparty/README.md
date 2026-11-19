# Third-party code

Vendored sources, kept unmodified. Each directory keeps its upstream license.

| Directory | Project | Version | License |
|-----------|---------|---------|---------|
| `minhook` | MinHook (x86/x64 API hooking library) | v1.3.3 (`9fbd087432700d73fc571118d6a9697a36443d88`) | BSD 2-Clause, see `minhook/LICENSE.txt` |
| `imgui` | Dear ImGui (immediate-mode GUI), core plus the DirectX 11 and Win32 backends | v1.93.0 (tag object `c1aaac65e896a45f81f47a4d68f9959e0f86c859`) | MIT, see `imgui/LICENSE.txt` |

MinHook: only the `include/` and `src/` trees plus license and author files
are kept. Dear ImGui: only the core sources, `imconfig.h` (unchanged), the
`imgui_impl_dx11` and `imgui_impl_win32` backends and the license are kept.
The `imgui_core` target is what panel plugins compile into their own DLL; the
loader links `imgui`, which adds the two backends. Upstream build files are
replaced by `CMakeLists.txt` in this directory.
