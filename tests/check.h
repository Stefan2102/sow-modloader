#pragma once

// Minimal test helpers: each test executable runs its checks and returns a
// non-zero exit code if any failed, which is what CTest looks at.

#include <cstdio>

namespace sml::test {

inline int& failures() {
    static int count = 0;
    return count;
}

inline void report(bool ok, const char* expr, const char* file, int line) {
    if (!ok) {
        ++failures();
        std::fprintf(stderr, "%s(%d): check failed: %s\n", file, line, expr);
    }
}

inline int finish() {
    if (failures() != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", failures());
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}

} // namespace sml::test

#define SML_CHECK(expr) ::sml::test::report(static_cast<bool>(expr), #expr, __FILE__, __LINE__)
