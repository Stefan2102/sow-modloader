#include "host_api.h"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstring>
#include <system_error>

#include "log.h"
#include "module.h"
#include "overlay.h"
#include "pattern.h"
#include "text.h"

namespace sml {

namespace {

// The internal enums double as ABI values.
static_assert(static_cast<int>(hooks::Status::Ok) == SML_OK);
static_assert(static_cast<int>(hooks::Status::InvalidArgument) == SML_INVALID_ARGUMENT);
static_assert(static_cast<int>(hooks::Status::NotInitialized) == SML_NOT_INITIALIZED);
static_assert(static_cast<int>(hooks::Status::AlreadyHooked) == SML_ALREADY_HOOKED);
static_assert(static_cast<int>(hooks::Status::NotFound) == SML_NOT_FOUND);
static_assert(static_cast<int>(hooks::Status::NotExecutable) == SML_NOT_EXECUTABLE);
static_assert(static_cast<int>(hooks::Status::Unsupported) == SML_UNSUPPORTED);
static_assert(static_cast<int>(hooks::Status::MemoryError) == SML_MEMORY_ERROR);
static_assert(static_cast<int>(hooks::Status::Failed) == SML_FAILED);
static_assert(static_cast<int>(hooks::Status::Reserved) == SML_RESERVED_TARGET);
static_assert(static_cast<int>(log::Level::Trace) == SML_LOG_TRACE);
static_assert(static_cast<int>(log::Level::Error) == SML_LOG_ERROR);

std::atomic<bool> g_game_ready{false};
SmlVersion g_game_version{};

PluginServices& services_of(const SmlHost* host) {
    return *reinterpret_cast<const PluginContext*>(host)->services;
}

SmlStatus to_status(hooks::Status status) noexcept {
    // hooks::Status values mirror SmlStatus by design.
    return static_cast<SmlStatus>(status);
}

// Copies text into a caller buffer including the terminator.
SmlStatus copy_out(std::string_view text, char* buffer, std::size_t capacity,
                   std::size_t* out_length) {
    if (out_length != nullptr) {
        *out_length = text.size();
    }
    if (buffer == nullptr || capacity < text.size() + 1) {
        return SML_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, text.data(), text.size());
    buffer[text.size()] = '\0';
    return SML_OK;
}

bool resolve_module(const char* name, ModuleInfo& out) {
    HMODULE module = nullptr;
    if (name == nullptr) {
        module = GetModuleHandleW(nullptr);
    } else {
        const std::wstring wide = to_wide(name);
        if (wide.empty()) {
            return false;
        }
        module = GetModuleHandleW(wide.c_str());
    }
    return query_module(module, out);
}

// The plugin's settings file, named after the plugin itself.
std::filesystem::path settings_path(const PluginServices& services) {
    return services.data_dir / (to_wide(services.name) + L".ini");
}

// Loads <PluginName>.ini on first use. Caller holds services.config_mutex.
Ini& config_of(PluginServices& services) {
    if (!services.config) {
        services.config.emplace();
        services.config->load(settings_path(services));
    }
    return *services.config;
}

// --- SmlHost entry points --------------------------------------------------

// No C++ exception may cross into plugin code. Every entry point below is
// reached through a wrapper that turns one into SML_FAILED; logging drops
// the message instead.
template <class Fn>
SmlStatus guarded(Fn&& fn) noexcept {
    try {
        return fn();
    } catch (...) {
        return SML_FAILED;
    }
}

void host_log(const SmlHost* host, SmlLogLevel level, const char* format, ...) noexcept {
    if (host == nullptr || format == nullptr || level < SML_LOG_TRACE || level > SML_LOG_ERROR) {
        return;
    }
    va_list args;
    va_start(args, format);
    try {
        const auto lvl = static_cast<log::Level>(level);
        log::Logger& logger = log::global();
        if (logger.enabled(lvl)) {
            logger.vwrite(lvl, services_of(host).name, format, args);
        }
    } catch (...) {
    }
    va_end(args);
}

SmlStatus host_hook_create(const SmlHost* host, void* target, void* detour, void** original,
                           SmlHookId* out_id) {
    if (host == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    PluginServices& services = services_of(host);
    const hooks::Status status = hooks::create(services.owner, target, detour, original, out_id);
    if (status != hooks::Status::Ok) {
        log::global().write(log::Level::Warn, services.name,
                            std::format("hook_create at {} failed: {}", target,
                                        hooks::status_text(status)));
    }
    return to_status(status);
}

SmlStatus host_hook_enable(const SmlHost* host, SmlHookId id) {
    return host ? to_status(hooks::enable(services_of(host).owner, id)) : SML_INVALID_ARGUMENT;
}

SmlStatus host_hook_disable(const SmlHost* host, SmlHookId id) {
    return host ? to_status(hooks::disable(services_of(host).owner, id)) : SML_INVALID_ARGUMENT;
}

SmlStatus host_hook_remove(const SmlHost* host, SmlHookId id) {
    return host ? to_status(hooks::remove(services_of(host).owner, id)) : SML_INVALID_ARGUMENT;
}

SmlStatus host_module_info(const SmlHost* host, const char* module, SmlModuleInfo* out) {
    if (host == nullptr || out == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    ModuleInfo info;
    if (!resolve_module(module, info)) {
        return SML_NOT_FOUND;
    }
    out->base = info.base;
    out->size = info.size;
    return SML_OK;
}

SmlStatus host_pattern_find(const SmlHost* host, const char* module, const char* pattern,
                            uintptr_t* out_address) {
    if (host == nullptr || pattern == nullptr || out_address == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    *out_address = 0;
    const auto parsed = pattern::parse(pattern);
    if (!parsed) {
        return SML_INVALID_ARGUMENT;
    }
    ModuleInfo info;
    if (!resolve_module(module, info)) {
        return SML_NOT_FOUND;
    }
    *out_address = pattern::find_in_module(info, *parsed);
    return *out_address != 0 ? SML_OK : SML_NOT_FOUND;
}

SmlStatus host_pattern_find_all(const SmlHost* host, const char* module, const char* pattern,
                                uintptr_t* out_addresses, size_t capacity, size_t* out_count) {
    if (host == nullptr || pattern == nullptr || out_count == nullptr ||
        (out_addresses == nullptr && capacity != 0)) {
        return SML_INVALID_ARGUMENT;
    }
    *out_count = 0;
    const auto parsed = pattern::parse(pattern);
    if (!parsed) {
        return SML_INVALID_ARGUMENT;
    }
    ModuleInfo info;
    if (!resolve_module(module, info)) {
        return SML_NOT_FOUND;
    }
    const auto matches = pattern::find_all_in_module(info, *parsed);
    *out_count = matches.size();
    const std::size_t written = std::min(capacity, matches.size());
    for (std::size_t i = 0; i < written; ++i) {
        out_addresses[i] = matches[i];
    }
    if (matches.empty()) {
        return SML_NOT_FOUND;
    }
    return written == matches.size() ? SML_OK : SML_BUFFER_TOO_SMALL;
}

bool host_is_game_ready(const SmlHost* /*host*/) noexcept {
    return game_ready();
}

SmlStatus host_plugin_dir(const SmlHost* host, char* buffer, size_t capacity,
                          size_t* out_length) {
    if (host == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    PluginServices& services = services_of(host);
    std::error_code ec;
    std::filesystem::create_directories(services.data_dir, ec);
    if (ec) {
        return SML_FAILED;
    }
    return copy_out(to_utf8(services.data_dir.native()), buffer, capacity, out_length);
}

SmlStatus host_config_get(const SmlHost* host, const char* section, const char* key,
                          char* buffer, size_t capacity, size_t* out_length) {
    if (host == nullptr || section == nullptr || key == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    PluginServices& services = services_of(host);
    std::lock_guard lock(services.config_mutex);
    const auto value = config_of(services).get(section, key);
    if (!value) {
        if (out_length != nullptr) {
            *out_length = 0;
        }
        return SML_NOT_FOUND;
    }
    return copy_out(*value, buffer, capacity, out_length);
}

SmlStatus host_config_set(const SmlHost* host, const char* section, const char* key,
                          const char* value) {
    if (host == nullptr || section == nullptr || key == nullptr || value == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    PluginServices& services = services_of(host);
    std::lock_guard lock(services.config_mutex);
    Ini& config = config_of(services);
    config.set(section, key, value);
    return config.save(settings_path(services)) ? SML_OK : SML_FAILED;
}

SmlStatus host_ui_register_panel(const SmlHost* host, const char* title,
                                 uint32_t imgui_version, SmlUiPanelDrawFn draw, void* user) {
    if (host == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    PluginServices& services = services_of(host);
    return overlay::add_panel(services.owner, services.name, host, title, imgui_version, nullptr,
                              draw, user);
}

SmlStatus host_ui_register_panel_ex(const SmlHost* host, const char* title,
                                    const SmlUiLayout* layout, SmlUiPanelDrawFn draw, void* user) {
    if (host == nullptr || layout == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    PluginServices& services = services_of(host);
    return overlay::add_panel(services.owner, services.name, host, title, layout->imgui_version,
                              layout, draw, user);
}

SmlStatus host_ui_imgui_context(const SmlHost* host, void** context, SmlUiAllocFn* alloc,
                                SmlUiFreeFn* free_fn, void** user) {
    if (host == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    return overlay::imgui_context(context, alloc, free_fn, user);
}

SmlStatus host_run_on_game_thread(const SmlHost* host, SmlUiTaskFn fn, void* user) {
    if (host == nullptr) {
        return SML_INVALID_ARGUMENT;
    }
    PluginServices& services = services_of(host);
    return overlay::queue_task(services.owner, host, fn, user);
}

} // namespace

std::unique_ptr<PluginContext> make_plugin_context(PluginServices& services) {
    auto context = std::make_unique<PluginContext>();
    SmlHost& host = context->host;
    host.size = sizeof(SmlHost);
    host.api_version = SML_API_VERSION;
    host.loader_version = loader_version();
    host.game_version = g_game_version;
    host.log = &host_log;
    host.hook_create = [](const SmlHost* h, void* target, void* detour, void** original,
                          SmlHookId* id) noexcept {
        return guarded([&] { return host_hook_create(h, target, detour, original, id); });
    };
    host.hook_enable = [](const SmlHost* h, SmlHookId id) noexcept {
        return guarded([&] { return host_hook_enable(h, id); });
    };
    host.hook_disable = [](const SmlHost* h, SmlHookId id) noexcept {
        return guarded([&] { return host_hook_disable(h, id); });
    };
    host.hook_remove = [](const SmlHost* h, SmlHookId id) noexcept {
        return guarded([&] { return host_hook_remove(h, id); });
    };
    host.module_info = [](const SmlHost* h, const char* module, SmlModuleInfo* out) noexcept {
        return guarded([&] { return host_module_info(h, module, out); });
    };
    host.pattern_find = [](const SmlHost* h, const char* module, const char* pattern,
                           uintptr_t* out) noexcept {
        return guarded([&] { return host_pattern_find(h, module, pattern, out); });
    };
    host.pattern_find_all = [](const SmlHost* h, const char* module, const char* pattern,
                               uintptr_t* out, size_t capacity, size_t* count) noexcept {
        return guarded(
            [&] { return host_pattern_find_all(h, module, pattern, out, capacity, count); });
    };
    host.is_game_ready = &host_is_game_ready;
    host.plugin_dir = [](const SmlHost* h, char* buffer, size_t capacity, size_t* length) noexcept {
        return guarded([&] { return host_plugin_dir(h, buffer, capacity, length); });
    };
    host.config_get = [](const SmlHost* h, const char* section, const char* key, char* buffer,
                         size_t capacity, size_t* length) noexcept {
        return guarded([&] { return host_config_get(h, section, key, buffer, capacity, length); });
    };
    host.config_set = [](const SmlHost* h, const char* section, const char* key,
                         const char* value) noexcept {
        return guarded([&] { return host_config_set(h, section, key, value); });
    };
    host.ui_register_panel = [](const SmlHost* h, const char* title, uint32_t imgui_version,
                                SmlUiPanelDrawFn draw, void* user) noexcept {
        return guarded([&] {
            return host_ui_register_panel(h, title, imgui_version, draw, user);
        });
    };
    host.ui_imgui_context = [](const SmlHost* h, void** context, SmlUiAllocFn* alloc,
                               SmlUiFreeFn* free_fn, void** user) noexcept {
        return guarded([&] { return host_ui_imgui_context(h, context, alloc, free_fn, user); });
    };
    host.run_on_game_thread = [](const SmlHost* h, SmlUiTaskFn fn, void* user) noexcept {
        return guarded([&] { return host_run_on_game_thread(h, fn, user); });
    };
    host.ui_overlay_visible = [](const SmlHost* /*h*/) noexcept { return overlay::is_visible(); };
    host.game_window = [](const SmlHost* /*h*/) noexcept { return overlay::game_window(); };
    host.ui_register_panel_ex = [](const SmlHost* h, const char* title, const SmlUiLayout* layout,
                                   SmlUiPanelDrawFn draw, void* user) noexcept {
        return guarded([&] { return host_ui_register_panel_ex(h, title, layout, draw, user); });
    };
    context->services = &services;
    return context;
}

void set_game_version(const SmlVersion& version) noexcept {
    g_game_version = version;
}

void set_game_ready(bool ready) noexcept {
    g_game_ready.store(ready, std::memory_order_release);
}

bool game_ready() noexcept {
    return g_game_ready.load(std::memory_order_acquire);
}

SmlVersion loader_version() noexcept {
    return {SML_LOADER_VERSION_MAJOR, SML_LOADER_VERSION_MINOR, SML_LOADER_VERSION_PATCH, 0};
}

} // namespace sml
