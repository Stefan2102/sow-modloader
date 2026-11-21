// Checks that guarded calls survive crashes, C++ exceptions and repeated
// stack overflows on the same thread.

#include "guard.h"

#include <windows.h>

#include <stdexcept>

#include "check.h"

namespace {

volatile int* g_null = nullptr;
int g_calls = 0;

#pragma warning(push)
#pragma warning(disable : 4717) // recursive on all paths: that is the point
__declspec(noinline) int recurse(volatile int depth) {
    volatile char pad[4096];
    pad[0] = static_cast<char>(depth);
    return recurse(depth + 1) + pad[0];
}
#pragma warning(pop)

} // namespace

int main() {
    sml::guard::Fault fault;
    SML_CHECK(sml::guard::call([](void*) { ++g_calls; }, nullptr, fault));
    SML_CHECK(g_calls == 1);

    fault = {};
    SML_CHECK(!sml::guard::call([](void*) { *g_null = 1; }, nullptr, fault));
    SML_CHECK(!fault.cpp && fault.code == EXCEPTION_ACCESS_VIOLATION);
    SML_CHECK(sml::guard::describe(fault) == "crashed with exception 0xC0000005");

    fault = {};
    SML_CHECK(!sml::guard::call([](void*) { throw std::runtime_error("x"); }, nullptr, fault));
    SML_CHECK(fault.cpp);
    SML_CHECK(sml::guard::describe(fault) == "threw a C++ exception");

    // Twice: the second overflow is only caught if the guard page was reset.
    for (int i = 0; i < 2; ++i) {
        fault = {};
        SML_CHECK(!sml::guard::call([](void*) { recurse(0); }, nullptr, fault));
        SML_CHECK(fault.code == EXCEPTION_STACK_OVERFLOW);
    }

    SML_CHECK(sml::guard::call([](void*) { ++g_calls; }, nullptr, fault));
    SML_CHECK(g_calls == 2);
    return sml::test::finish();
}
