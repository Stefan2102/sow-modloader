#include "pattern.h"

#include <windows.h>

#include <array>
#include <cstring>
#include <format>
#include <string>

#include "check.h"

namespace {

void test_parse() {
    const auto p = sml::pattern::parse("48 8b ?? ? E8");
    SML_CHECK(p.has_value());
    if (p) {
        SML_CHECK(p->size() == 5);
        SML_CHECK(p->bytes[0] == 0x48 && p->bytes[1] == 0x8B && p->bytes[4] == 0xE8);
        SML_CHECK(!p->wildcard[0] && p->wildcard[2] && p->wildcard[3]);
    }
    SML_CHECK(!sml::pattern::parse("").has_value());
    SML_CHECK(!sml::pattern::parse("?? ??").has_value());
    SML_CHECK(!sml::pattern::parse("4").has_value());
    SML_CHECK(!sml::pattern::parse("48 GG").has_value());
    SML_CHECK(!sml::pattern::parse("488B").has_value());
}

void test_find() {
    constexpr std::array<std::uint8_t, 12> data = {0x00, 0x48, 0x8B, 0x01, 0x02, 0xE8,
                                                   0x48, 0x8B, 0x03, 0x04, 0xE8, 0x90};
    const auto p = *sml::pattern::parse("48 8B ?? ?? E8");
    SML_CHECK(sml::pattern::find(data, p) == data.data() + 1);

    const auto all = sml::pattern::find_all(data, p);
    SML_CHECK(all.size() == 2);
    SML_CHECK(all.size() == 2 && all[1] == data.data() + 6);

    // Leading wildcard: the anchor is the first fixed byte.
    const auto lead = *sml::pattern::parse("?? 8B 03");
    SML_CHECK(sml::pattern::find(data, lead) == data.data() + 6);

    // Match at the very end of the range.
    const auto tail = *sml::pattern::parse("E8 90");
    SML_CHECK(sml::pattern::find(data, tail) == data.data() + 10);

    // Pattern longer than the range.
    const auto too_long = *sml::pattern::parse("00 48 8B 01 02 E8 48 8B 03 04 E8 90 00");
    SML_CHECK(sml::pattern::find(data, too_long) == nullptr);

    const auto missing = *sml::pattern::parse("48 8B 05");
    SML_CHECK(sml::pattern::find(data, missing) == nullptr);
}

__declspec(noinline) int scanned_function(int value) {
    static volatile int sink = 0;
    for (int i = 0; i < value; ++i) {
        sink = sink + i * 7;
    }
    return sink ^ 0x5A5A;
}

void test_module_scan() {
    sml::ModuleInfo module;
    SML_CHECK(sml::query_module(GetModuleHandleW(nullptr), module));
    SML_CHECK(!module.sections.empty());

    // Build a signature from the first bytes of a function in this executable.
    const auto* code = reinterpret_cast<const std::uint8_t*>(&scanned_function);
    std::string text;
    for (int i = 0; i < 16; ++i) {
        text += std::format("{:02X} ", code[i]);
    }
    const auto p = *sml::pattern::parse(text);

    const std::uintptr_t found = sml::pattern::find_in_module(module, p);
    SML_CHECK(found != 0);
    SML_CHECK(found != 0 && std::memcmp(reinterpret_cast<const void*>(found), code, 16) == 0);
    SML_CHECK(!sml::pattern::find_all_in_module(module, p).empty());

    SML_CHECK(!sml::query_module(nullptr, module));
}

} // namespace

int main() {
    test_parse();
    test_find();
    test_module_scan();
    return sml::test::finish();
}
