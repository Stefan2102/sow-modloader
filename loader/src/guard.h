#pragma once

#include <string>

// Runs plugin code so that a crash (SEH exception) or a C++ exception
// escaping it is caught and reported instead of ending the game.
namespace sml::guard {

struct Fault {
    unsigned long code = 0; // SEH exception code; 0 for a C++ exception
    bool cpp = false;       // a C++ exception escaped the call
};

using Fn = void (*)(void* context);

// Calls fn(context). Returns false and fills `fault` if it crashed or threw.
// After a stack overflow the thread's guard page is restored, so the thread
// survives a second overflow too.
bool call(Fn fn, void* context, Fault& fault) noexcept;

// "threw a C++ exception" or "crashed with exception 0xC0000005".
std::string describe(const Fault& fault);

} // namespace sml::guard
