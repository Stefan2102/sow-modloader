// Checks the export forwarding of the proxy DLLs:
//  - the winhttp proxy does not load the system winhttp.dll until an export
//    is called, and concurrent first calls all reach the real functions;
//  - the first-call resolver preserves integer and floating point arguments;
//  - exports missing from the system DLL return their configured value.

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <thread>
#include <vector>

#include "check.h"

namespace {

using CheckPlatformFn = BOOL(WINAPI*)();
using CrackUrlFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPURL_COMPONENTS);

HMODULE system_winhttp() {
    // Both modules share the base name, so look the system copy up by full path.
    wchar_t path[MAX_PATH];
    const UINT len = GetSystemDirectoryW(path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 16) {
        return nullptr;
    }
    wcscat_s(path, L"\\winhttp.dll");
    return GetModuleHandleW(path);
}

bool crack_url_works(CrackUrlFn crack_url) {
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    return crack_url(L"https://example.com:8443/path", 0, 0, &parts) == TRUE &&
           parts.nPort == 8443 && parts.dwHostNameLength == 11 &&
           std::wcsncmp(parts.lpszHostName, L"example.com", 11) == 0;
}

void test_winhttp_proxy(const wchar_t* path) {
    SML_CHECK(system_winhttp() == nullptr);

    HMODULE proxy = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    SML_CHECK(proxy != nullptr);
    if (proxy == nullptr) {
        return;
    }

    // Loading the proxy must not load the system DLL (nothing under the loader lock).
    SML_CHECK(system_winhttp() == nullptr);

    auto check_platform =
        reinterpret_cast<CheckPlatformFn>(GetProcAddress(proxy, "WinHttpCheckPlatform"));
    auto crack_url = reinterpret_cast<CrackUrlFn>(GetProcAddress(proxy, "WinHttpCrackUrl"));
    SML_CHECK(check_platform != nullptr && crack_url != nullptr);
    if (check_platform == nullptr || crack_url == nullptr) {
        return;
    }

    // Many threads make the very first calls at the same moment.
    constexpr int kThreads = 16;
    HANDLE go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            WaitForSingleObject(go, INFINITE);
            if (check_platform() != TRUE || !crack_url_works(crack_url)) {
                ++failures;
            }
        });
    }
    SetEvent(go);
    for (auto& thread : threads) {
        thread.join();
    }
    CloseHandle(go);
    SML_CHECK(failures.load() == 0);

    HMODULE system = system_winhttp();
    SML_CHECK(system != nullptr);
    SML_CHECK(system != proxy);

    // Resolved calls keep working, and the game's only static import exists.
    SML_CHECK(check_platform() == TRUE);
    SML_CHECK(GetProcAddress(proxy, "WinHttpAddRequestHeaders") != nullptr);
}

int compare_ints(const void* a, const void* b) {
    const int x = *static_cast<const int*>(a);
    const int y = *static_cast<const int*>(b);
    return (x > y) - (x < y);
}

void test_resolver_arguments(const wchar_t* path) {
    HMODULE proxy = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    SML_CHECK(proxy != nullptr);
    if (proxy == nullptr) {
        return;
    }

    using PowFn = double (*)(double, double);
    using FmaFn = double (*)(double, double, double);
    using QsortFn = void (*)(void*, size_t, size_t, int (*)(const void*, const void*));
    using MissingFn = std::uint64_t (*)(std::uint64_t, std::uint64_t);

    auto pow_fn = reinterpret_cast<PowFn>(GetProcAddress(proxy, "pow"));
    auto fma_fn = reinterpret_cast<FmaFn>(GetProcAddress(proxy, "fma"));
    auto qsort_fn = reinterpret_cast<QsortFn>(GetProcAddress(proxy, "qsort"));
    auto missing_value = reinterpret_cast<MissingFn>(GetProcAddress(proxy, "SmlTestMissingWithValue"));
    auto missing_default = reinterpret_cast<MissingFn>(GetProcAddress(proxy, "SmlTestMissingDefault"));
    SML_CHECK(pow_fn && fma_fn && qsort_fn && missing_value && missing_default);
    if (!(pow_fn && fma_fn && qsort_fn && missing_value && missing_default)) {
        return;
    }

    // First calls go through the resolver; arguments must arrive intact.
    SML_CHECK(pow_fn(2.0, 10.0) == 1024.0);
    SML_CHECK(fma_fn(3.0, 4.0, 5.0) == 17.0);
    int values[] = {5, 3, 9, 1};
    qsort_fn(values, 4, sizeof(int), &compare_ints);
    SML_CHECK(values[0] == 1 && values[1] == 3 && values[2] == 5 && values[3] == 9);

    // Second calls go straight to the patched slot.
    SML_CHECK(pow_fn(3.0, 2.0) == 9.0);

    for (int round = 0; round < 2; ++round) {
        SetLastError(0);
        SML_CHECK(missing_value(1, 2) == 0x80004001ull);
        SML_CHECK(GetLastError() == ERROR_PROC_NOT_FOUND);
        SetLastError(0);
        SML_CHECK(missing_default(1, 2) == 0);
        SML_CHECK(GetLastError() == ERROR_PROC_NOT_FOUND);
    }
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) {
        std::fwprintf(stderr, L"usage: %ls <winhttp proxy dll> <test proxy dll>\n", argv[0]);
        return 2;
    }
    test_winhttp_proxy(argv[1]);
    test_resolver_arguments(argv[2]);
    return sml::test::finish();
}
