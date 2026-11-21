#include "paths.h"

#include <string>

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace sml::paths {

std::filesystem::path module_path(HMODULE module) {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len =
            GetModuleFileNameW(module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len == 0) {
            return {};
        }
        if (len < buffer.size()) {
            buffer.resize(len);
            return std::filesystem::path(buffer);
        }
        buffer.resize(buffer.size() * 2);
    }
}

HMODULE self_module() noexcept {
    return reinterpret_cast<HMODULE>(&__ImageBase);
}

std::filesystem::path loader_dir() {
    return module_path(self_module()).parent_path();
}

std::filesystem::path mods_dir() {
    return loader_dir() / L"mods";
}

} // namespace sml::paths
