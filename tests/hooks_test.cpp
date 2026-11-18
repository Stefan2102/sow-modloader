#include "hooks.h"

#include <MinHook.h>

#include "check.h"

namespace {

volatile int g_counter = 0;

// Large enough to be patched and kept out of line so the hook is observable.
__declspec(noinline) int target_function(int a, int b) {
    for (int i = 0; i < a; ++i) {
        g_counter = g_counter + 1;
    }
    return a * 3 + b;
}

using TargetFn = int (*)(int, int);
TargetFn g_original = nullptr;

int detour_function(int a, int b) {
    return g_original(a, b) + 1000;
}

int call_target(int a, int b) {
    // Call through a volatile pointer so the compiler cannot fold the call.
    TargetFn volatile fn = &target_function;
    return fn(a, b);
}

void test_lifecycle() {
    using sml::hooks::Status;
    constexpr sml::hooks::Owner kPlugin = 7;
    constexpr sml::hooks::Owner kOther = 8;

    sml::hooks::HookId id = 0;
    SML_CHECK(sml::hooks::create(kPlugin, reinterpret_cast<void*>(&target_function),
                                 reinterpret_cast<void*>(&detour_function),
                                 reinterpret_cast<void**>(&g_original),
                                 &id) == Status::NotInitialized);

    SML_CHECK(sml::hooks::initialize() == Status::Ok);
    SML_CHECK(sml::hooks::create(kPlugin, nullptr, nullptr, nullptr, &id) ==
              Status::InvalidArgument);

    SML_CHECK(sml::hooks::create(kPlugin, reinterpret_cast<void*>(&target_function),
                                 reinterpret_cast<void*>(&detour_function),
                                 reinterpret_cast<void**>(&g_original), &id) == Status::Ok);
    SML_CHECK(g_original != nullptr);
    SML_CHECK(sml::hooks::count(kPlugin) == 1);

    // Created hooks start disabled.
    SML_CHECK(call_target(2, 1) == 7);

    // Another owner cannot touch the hook.
    SML_CHECK(sml::hooks::enable(kOther, id) == Status::NotFound);

    SML_CHECK(sml::hooks::enable(kPlugin, id) == Status::Ok);
    SML_CHECK(call_target(2, 1) == 1007);

    SML_CHECK(sml::hooks::disable(kPlugin, id) == Status::Ok);
    SML_CHECK(call_target(2, 1) == 7);

    SML_CHECK(sml::hooks::enable(kPlugin, id) == Status::Ok);
    const auto removed = sml::hooks::remove_all(kPlugin);
    SML_CHECK(removed.removed == 1 && removed.failed == 0);
    SML_CHECK(sml::hooks::count(kPlugin) == 0);
    SML_CHECK(call_target(2, 1) == 7);
    SML_CHECK(sml::hooks::remove(kPlugin, id) == Status::NotFound);

    sml::hooks::shutdown();
}

} // namespace

// A hook that cannot be removed must be reported, not silently dropped.
void test_removal_failure() {
    using sml::hooks::Status;
    constexpr sml::hooks::Owner kPlugin = 9;
    SML_CHECK(sml::hooks::initialize() == Status::Ok);
    sml::hooks::HookId id = 0;
    SML_CHECK(sml::hooks::create(kPlugin, reinterpret_cast<void*>(&target_function),
                                 reinterpret_cast<void*>(&detour_function),
                                 reinterpret_cast<void**>(&g_original), &id) == Status::Ok);

    // Pull the hooking engine away underneath the manager.
    SML_CHECK(MH_Uninitialize() == MH_OK);

    const auto result = sml::hooks::remove_all(kPlugin);
    SML_CHECK(result.removed == 0 && result.failed == 1);
    SML_CHECK(sml::hooks::count(kPlugin) == 1);
    sml::hooks::shutdown();
}

int main() {
    test_lifecycle();
    test_removal_failure();
    return sml::test::finish();
}
