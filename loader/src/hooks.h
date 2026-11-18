#pragma once

#include <cstdint>
#include <string_view>

// Inline function hooks with ownership tracking. Every hook belongs to an
// owner (0 = the loader, otherwise a plugin), so all hooks of a plugin can
// be removed when that plugin is disabled.
namespace sml::hooks {

using Owner = std::uint32_t;
using HookId = std::uint64_t;

constexpr Owner kLoaderOwner = 0;

// Numeric values are part of the plugin ABI (see SmlStatus).
enum class Status : int {
    Ok = 0,
    InvalidArgument = 1,
    NotInitialized = 2,
    AlreadyHooked = 3,
    NotFound = 4,
    NotExecutable = 5,
    Unsupported = 6,
    MemoryError = 7,
    Failed = 8,
};

std::string_view status_text(Status status) noexcept;

Status initialize();
// Removes every hook and shuts the hooking engine down.
void shutdown();

// Creates a disabled hook. *original receives a callable trampoline to the
// unhooked function and is valid once the hook is created.
Status create(Owner owner, void* target, void* detour, void** original, HookId* id);
Status enable(Owner owner, HookId id);
Status disable(Owner owner, HookId id);
Status remove(Owner owner, HookId id);

struct RemoveResult {
    std::size_t removed = 0;
    std::size_t failed = 0; // still installed; their detours remain active
};

// Removes all hooks of an owner. Hooks that cannot be removed stay recorded.
RemoveResult remove_all(Owner owner);

std::size_t count(Owner owner);

} // namespace sml::hooks
