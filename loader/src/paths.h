#pragma once

#include <windows.h>

#include <filesystem>

// Every path the loader uses is derived from where its own DLL lives, never
// from the working directory or a hard-coded location.
namespace sml::paths {

// Full path of a loaded module (nullptr = the process executable).
std::filesystem::path module_path(HMODULE module);

// Module that contains this code (the loader DLL, or a test executable).
HMODULE self_module() noexcept;

// Directory containing the loader DLL, i.e. the game's x64 directory.
std::filesystem::path loader_dir();

// Root for plugins, configuration and logs: <loader_dir>/mods.
std::filesystem::path mods_dir();

} // namespace sml::paths
