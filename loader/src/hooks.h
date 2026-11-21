#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

// Inline function hooks with ownership tracking. Every hook belongs to an
// owner (0 = the loader, otherwise a plugin), so all hooks of a plugin can
// be disabled when that plugin is disabled, and removed when it is unloaded.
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
    // 9 is SML_BUFFER_TOO_SMALL, which hooks never return.
    Reserved = 10, // the target belongs to the loader
};

std::string_view status_text(Status status) noexcept;

Status initialize();

// Marks a function the loader hooks for its own lifecycle (window creation,
// process exit). Plugins get Status::Reserved when they try to hook it, so
// they cannot bypass or break the loader's game-ready and shutdown events.
void reserve(void* target);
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
// This frees their trampolines, so only call it once no thread can still be
// running the owner's detours (the owner is being unloaded or never ran).
RemoveResult remove_all(Owner owner);

struct DisableResult {
    std::size_t disabled = 0;
    std::size_t failed = 0; // still enabled; their detours remain active
};

// Disables all hooks of an owner that stays loaded, e.g. after it crashed.
// The hooks stay created, so their trampolines remain valid for a thread
// that is already inside one of the owner's detours. From then on the owner
// can no longer create or enable hooks (Status::Failed); disable and remove
// still work.
DisableResult disable_owner(Owner owner);

std::size_t count(Owner owner);

// Bytes an inline hook may overwrite around `target` (MinHook writes a
// 5-byte jump at the target, or a short jump plus a 5-byte jump just above
// it), with some slack.
constexpr std::size_t kPatchBefore = 8;
constexpr std::size_t kPatchAfter = 16;

struct PatchRange {
    std::uintptr_t begin = 0;
    std::size_t size = 0;
};

// Every range any hook has patched since initialize(), including hooks that
// were removed again. Used to leave hook patches out of the code check.
std::vector<PatchRange> patched_ranges();

} // namespace sml::hooks
