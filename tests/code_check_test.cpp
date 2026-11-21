#include "code_check.h"

#include <windows.h>

#include <cstring>

#include "check.h"

namespace {

void test_hash_range() {
    unsigned char buffer[100];
    for (int i = 0; i < 100; ++i) {
        buffer[i] = static_cast<unsigned char>(i * 7);
    }
    std::uint64_t a = 1, b = 1;
    SML_CHECK(sml::code_check::hash_range(buffer, sizeof(buffer), &a));
    SML_CHECK(sml::code_check::hash_range(buffer, sizeof(buffer), &b));
    SML_CHECK(a == b);

    // A change in the tail bytes (not a whole word) must show up too.
    buffer[99] ^= 1;
    std::uint64_t c = 1;
    SML_CHECK(sml::code_check::hash_range(buffer, sizeof(buffer), &c));
    SML_CHECK(c != a);

    // Inaccessible memory is reported instead of crashing.
    void* page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    SML_CHECK(page != nullptr);
    std::uint64_t d = 1;
    SML_CHECK(!sml::code_check::hash_range(page, 4096, &d));
    VirtualFree(page, 0, MEM_RELEASE);
}

void test_snapshots() {
    using sml::code_check::Verdict;
    sml::ModuleInfo module;
    SML_CHECK(sml::query_module(GetModuleHandleW(nullptr), module));

    const auto first = sml::code_check::take(module);
    const auto second = sml::code_check::take(module);
    SML_CHECK(!first.sections.empty());
    SML_CHECK(first.sections[0].code_bytes > 0);

    const auto same = sml::code_check::compare(first, second);
    SML_CHECK(same.verdict == Verdict::Unchanged);
    SML_CHECK(same.lines.size() == first.sections.size());
    SML_CHECK(!same.lines.empty() && same.lines[0].find("code unchanged") != std::string::npos);

    auto modified = second;
    modified.sections[0].pages[0].hash ^= 1;
    const auto changed = sml::code_check::compare(first, modified);
    SML_CHECK(changed.verdict == Verdict::Changed);
    SML_CHECK(changed.lines[0].find("code changed") != std::string::npos);

    // A change inside a hooked range is expected and left out.
    const sml::code_check::Range hook{modified.sections[0].pages[0].begin + 16, 5};
    const auto masked = sml::code_check::compare(first, modified, {&hook, 1});
    SML_CHECK(masked.verdict == Verdict::Unchanged);
    SML_CHECK(masked.masked_bytes == modified.sections[0].pages[0].size);
    SML_CHECK(masked.lines[0].find("hooked pages not compared") != std::string::npos);
}

// A section holding both code and writable data, like the game's: data
// changes must be ignored, code changes must be reported.
void test_mixed_section() {
    using sml::code_check::Verdict;
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const std::size_t page = info.dwPageSize;

    auto* base = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, page * 2, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    SML_CHECK(base != nullptr);
    if (base == nullptr) {
        return;
    }
    std::memset(base, 0xC3, page * 2);
    DWORD old = 0;
    SML_CHECK(VirtualProtect(base, page, PAGE_EXECUTE_READ, &old)); // page 0: code, page 1: data

    sml::ModuleInfo module;
    module.base = reinterpret_cast<std::uintptr_t>(base);
    module.size = page * 2;
    module.sections.push_back(
        {".mixed", module.base, page * 2, IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE});

    const auto before = sml::code_check::take(module);
    SML_CHECK(before.sections.size() == 1);
    SML_CHECK(before.sections[0].code_bytes == page);
    SML_CHECK(before.sections[0].writable_bytes == page);

    base[page + 10] = 0x00; // data changes
    const auto data_only = sml::code_check::compare(before, sml::code_check::take(module));
    SML_CHECK(data_only.verdict == Verdict::Unchanged);
    SML_CHECK(data_only.compared_bytes == page && data_only.unchecked_bytes == page);
    SML_CHECK(data_only.lines[0].find("writable bytes not compared") != std::string::npos);

    SML_CHECK(VirtualProtect(base, page, PAGE_READWRITE, &old));
    base[10] = 0x90; // code changes
    SML_CHECK(VirtualProtect(base, page, PAGE_EXECUTE_READ, &old));
    SML_CHECK(sml::code_check::compare(before, sml::code_check::take(module)).verdict ==
              Verdict::Changed);

    // Only writable pages: nothing to compare.
    SML_CHECK(VirtualProtect(base, page, PAGE_EXECUTE_READWRITE, &old));
    const auto writable_only = sml::code_check::take(module);
    SML_CHECK(sml::code_check::compare(writable_only, writable_only).verdict ==
              Verdict::Inconclusive);

    VirtualFree(base, 0, MEM_RELEASE);
}

} // namespace

int main() {
    test_hash_range();
    test_snapshots();
    test_mixed_section();
    return sml::test::finish();
}
