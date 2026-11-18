#include "hooks.h"

#include <MinHook.h>

#include <mutex>
#include <unordered_map>

namespace sml::hooks {

namespace {

struct Hook {
    Owner owner = kLoaderOwner;
    void* target = nullptr;
    bool enabled = false;
};

std::mutex g_mutex;
bool g_initialized = false;
HookId g_next_id = 1;
std::unordered_map<HookId, Hook> g_hooks;

Status from_mh(MH_STATUS status) noexcept {
    switch (status) {
    case MH_OK: return Status::Ok;
    case MH_ERROR_NOT_INITIALIZED: return Status::NotInitialized;
    case MH_ERROR_ALREADY_CREATED:
    case MH_ERROR_ENABLED: return Status::AlreadyHooked;
    case MH_ERROR_NOT_CREATED:
    case MH_ERROR_DISABLED: return Status::NotFound;
    case MH_ERROR_NOT_EXECUTABLE: return Status::NotExecutable;
    case MH_ERROR_UNSUPPORTED_FUNCTION: return Status::Unsupported;
    case MH_ERROR_MEMORY_ALLOC:
    case MH_ERROR_MEMORY_PROTECT: return Status::MemoryError;
    default: return Status::Failed;
    }
}

// Looks up a hook that belongs to the caller. Must hold g_mutex.
Hook* find_owned(Owner owner, HookId id) {
    const auto it = g_hooks.find(id);
    if (it == g_hooks.end() || it->second.owner != owner) {
        return nullptr;
    }
    return &it->second;
}

} // namespace

std::string_view status_text(Status status) noexcept {
    switch (status) {
    case Status::Ok: return "ok";
    case Status::InvalidArgument: return "invalid argument";
    case Status::NotInitialized: return "hooking engine not initialized";
    case Status::AlreadyHooked: return "target is already hooked";
    case Status::NotFound: return "hook not found";
    case Status::NotExecutable: return "target is not executable memory";
    case Status::Unsupported: return "target function cannot be hooked";
    case Status::MemoryError: return "memory allocation or protection failed";
    case Status::Failed: return "hooking failed";
    }
    return "unknown status";
}

Status initialize() {
    std::lock_guard lock(g_mutex);
    if (g_initialized) {
        return Status::Ok;
    }
    const Status status = from_mh(MH_Initialize());
    g_initialized = status == Status::Ok;
    return status;
}

void shutdown() {
    std::lock_guard lock(g_mutex);
    if (!g_initialized) {
        return;
    }
    MH_DisableHook(MH_ALL_HOOKS);
    for (const auto& [id, hook] : g_hooks) {
        MH_RemoveHook(hook.target);
    }
    g_hooks.clear();
    MH_Uninitialize();
    g_initialized = false;
}

Status create(Owner owner, void* target, void* detour, void** original, HookId* id) {
    if (target == nullptr || detour == nullptr || original == nullptr || id == nullptr) {
        return Status::InvalidArgument;
    }
    std::lock_guard lock(g_mutex);
    if (!g_initialized) {
        return Status::NotInitialized;
    }
    const Status status = from_mh(MH_CreateHook(target, detour, original));
    if (status != Status::Ok) {
        return status;
    }
    *id = g_next_id++;
    g_hooks.emplace(*id, Hook{owner, target, false});
    return Status::Ok;
}

Status enable(Owner owner, HookId id) {
    std::lock_guard lock(g_mutex);
    Hook* hook = find_owned(owner, id);
    if (hook == nullptr) {
        return Status::NotFound;
    }
    if (hook->enabled) {
        return Status::Ok;
    }
    const Status status = from_mh(MH_EnableHook(hook->target));
    hook->enabled = status == Status::Ok;
    return status;
}

Status disable(Owner owner, HookId id) {
    std::lock_guard lock(g_mutex);
    Hook* hook = find_owned(owner, id);
    if (hook == nullptr) {
        return Status::NotFound;
    }
    if (!hook->enabled) {
        return Status::Ok;
    }
    const Status status = from_mh(MH_DisableHook(hook->target));
    if (status == Status::Ok) {
        hook->enabled = false;
    }
    return status;
}

Status remove(Owner owner, HookId id) {
    std::lock_guard lock(g_mutex);
    Hook* hook = find_owned(owner, id);
    if (hook == nullptr) {
        return Status::NotFound;
    }
    const Status status = from_mh(MH_RemoveHook(hook->target));
    if (status == Status::Ok) {
        g_hooks.erase(id);
    }
    return status;
}

RemoveResult remove_all(Owner owner) {
    std::lock_guard lock(g_mutex);
    RemoveResult result;
    for (auto it = g_hooks.begin(); it != g_hooks.end();) {
        if (it->second.owner != owner) {
            ++it;
        } else if (MH_RemoveHook(it->second.target) == MH_OK) {
            it = g_hooks.erase(it);
            ++result.removed;
        } else {
            ++result.failed;
            ++it;
        }
    }
    return result;
}

std::size_t count(Owner owner) {
    std::lock_guard lock(g_mutex);
    std::size_t result = 0;
    for (const auto& [id, hook] : g_hooks) {
        if (hook.owner == owner) {
            ++result;
        }
    }
    return result;
}

} // namespace sml::hooks
