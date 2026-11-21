#include "log.h"

#include <windows.h>

#include <fstream>
#include <sstream>
#include <string>

#include "check.h"

namespace {

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void write_formatted(sml::log::Logger& logger, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logger.vwrite(sml::log::Level::Info, "plugin", fmt, args);
    va_end(args);
}

void test_levels() {
    sml::log::Level level{};
    SML_CHECK(sml::log::parse_level("WARNING", level) && level == sml::log::Level::Warn);
    SML_CHECK(sml::log::parse_level("trace", level) && level == sml::log::Level::Trace);
    SML_CHECK(!sml::log::parse_level("verbose", level));
}

void test_file_output() {
    wchar_t temp_dir[MAX_PATH];
    SML_CHECK(GetTempPathW(MAX_PATH, temp_dir) != 0);
    const std::filesystem::path dir = std::filesystem::path(temp_dir) / L"sml_log_test";
    const std::filesystem::path path = dir / L"test.log";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    {
        sml::log::Logger logger;
        SML_CHECK(logger.open(path));
        logger.set_min_level(sml::log::Level::Info);
        logger.write(sml::log::Level::Debug, "loader", "hidden");
        logger.write(sml::log::Level::Info, "loader", "visible");
        write_formatted(logger, "value=%d name=%s", 42, "abc");
        // Lines reach the file while it is still open, without close or flush.
        const std::string live = read_file(path);
        SML_CHECK(live.find("[INFO ] [loader] visible") != std::string::npos);
        SML_CHECK(live.find("[plugin] value=42 name=abc") != std::string::npos);
        logger.close();
    }

    const std::string first = read_file(path);
    SML_CHECK(first.find("hidden") == std::string::npos);
    SML_CHECK(first.find("[INFO ] [loader] visible") != std::string::npos);
    SML_CHECK(first.find("[plugin] value=42 name=abc") != std::string::npos);

    // Reopening keeps the previous run as test.old.log.
    {
        sml::log::Logger logger;
        SML_CHECK(logger.open(path));
        logger.write(sml::log::Level::Error, "loader", "second run");
    }
    SML_CHECK(read_file(dir / L"test.old.log") == first);
    SML_CHECK(read_file(path).find("second run") != std::string::npos);

    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main() {
    test_levels();
    test_file_output();
    return sml::test::finish();
}
