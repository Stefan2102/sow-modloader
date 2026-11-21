#include "guard.h"

#include <windows.h>

#include <malloc.h>

#include <format>

namespace sml::guard {

namespace {

// The C++ layer lives in its own function: a function with __try may not
// hold objects with destructors, and catch (...) under /EHsc only sees C++
// exceptions, so SEH exceptions pass through to the __except below.
bool call_cpp(Fn fn, void* context) {
    try {
        fn(context);
        return true;
    } catch (...) {
        return false;
    }
}

int filter(unsigned long code, Fault& fault) noexcept {
    fault.code = code;
    return EXCEPTION_EXECUTE_HANDLER;
}

} // namespace

bool call(Fn fn, void* context, Fault& fault) noexcept {
    __try {
        if (!call_cpp(fn, context)) {
            fault.cpp = true;
            fault.code = 0;
            return false;
        }
        return true;
    } __except (filter(GetExceptionCode(), fault)) {
        // The stack is unwound here; re-arm the guard page so the next
        // overflow on this thread is caught again instead of killing the
        // process.
        if (fault.code == EXCEPTION_STACK_OVERFLOW) {
            _resetstkoflw();
        }
        return false;
    }
}

std::string describe(const Fault& fault) {
    if (fault.cpp) {
        return "threw a C++ exception";
    }
    return std::format("crashed with exception 0x{:08X}", fault.code);
}

} // namespace sml::guard
