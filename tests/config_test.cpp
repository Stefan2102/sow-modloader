#include "config.h"

#include <windows.h>

#include <filesystem>

#include "check.h"

namespace {

void test_parse() {
    sml::Ini ini;
    ini.parse("\xEF\xBB\xBF"
              "top = 1\r\n"
              "; comment\r\n"
              "# another comment\n"
              "[General]\n"
              "  Name =  Value with spaces  \n"
              "Enabled=true\n"
              "Count = 42\n"
              "Hex = 0x1F\n"
              "Bad = 12abc\n"
              "no equals sign\n"
              "[Plugins]\n"
              "Example.dll = false\n");

    SML_CHECK(ini.get("", "top") == "1");
    SML_CHECK(ini.get("general", "name") == "Value with spaces");
    SML_CHECK(ini.get_bool("GENERAL", "ENABLED", false) == true);
    SML_CHECK(ini.get_int("General", "Count", 0) == 42);
    SML_CHECK(ini.get_int("General", "Hex", 0) == 31);
    SML_CHECK(ini.get_int("General", "Bad", -1) == -1);
    SML_CHECK(ini.get_int("General", "Missing", 7) == 7);
    SML_CHECK(ini.get_bool("Plugins", "example.DLL", true) == false);
    SML_CHECK(!ini.get("Missing", "key").has_value());
    SML_CHECK(ini.get_string("Missing", "key", "fallback") == "fallback");
    SML_CHECK(ini.sections().size() == 3);
}

void test_set_preserves_order() {
    sml::Ini ini;
    ini.set("B", "x", "1");
    ini.set("A", "y", "2");
    ini.set("b", "X", "3");
    SML_CHECK(ini.sections().size() == 2);
    SML_CHECK(ini.sections()[0].name == "B");
    SML_CHECK(ini.get("B", "x") == "3");
    SML_CHECK(ini.serialize() == "[B]\r\nx = 3\r\n\r\n[A]\r\ny = 2\r\n");
}

void test_quoted_values() {
    sml::Ini ini;
    ini.parse("[S]\n"
              "Suffix = \" [modded]\"\n"
              "Plain = \"quoted\"\n"
              "Inner = a \"b\" c\n"
              "Lone = \"\n");
    SML_CHECK(ini.get("S", "Suffix") == " [modded]");
    SML_CHECK(ini.get("S", "Plain") == "quoted");
    SML_CHECK(ini.get("S", "Inner") == "a \"b\" c");
    SML_CHECK(ini.get("S", "Lone") == "\"");

    // Values that would change on reload are written quoted.
    sml::Ini out;
    out.set("S", "Suffix", " [modded]");
    out.set("S", "Wrapped", "\"x\"");
    out.set("S", "Plain", "value");
    sml::Ini back;
    back.parse(out.serialize());
    SML_CHECK(back.get("S", "Suffix") == " [modded]");
    SML_CHECK(back.get("S", "Wrapped") == "\"x\"");
    SML_CHECK(back.get("S", "Plain") == "value");
    SML_CHECK(out.serialize().find("Plain = value\r\n") != std::string::npos);
}

void test_round_trip() {
    wchar_t temp_dir[MAX_PATH];
    SML_CHECK(GetTempPathW(MAX_PATH, temp_dir) != 0);
    const std::filesystem::path path =
        std::filesystem::path(temp_dir) / L"sml_config_test" / L"settings.ini";

    sml::Ini out;
    out.set("General", "LogLevel", "debug");
    out.set("LoadOrder", "1", "First.dll");
    SML_CHECK(out.save(path));

    sml::Ini in;
    SML_CHECK(in.load(path));
    SML_CHECK(in.get("general", "loglevel") == "debug");
    SML_CHECK(in.get("LoadOrder", "1") == "First.dll");

    std::error_code ec;
    std::filesystem::remove_all(path.parent_path(), ec);
    SML_CHECK(!in.load(path));
}

} // namespace

int main() {
    test_parse();
    test_set_preserves_order();
    test_quoted_values();
    test_round_trip();
    return sml::test::finish();
}
