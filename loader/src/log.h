#pragma once

#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <format>
#include <mutex>
#include <string_view>

namespace sml::log {

// Numeric values are part of the plugin ABI (see SmlLogLevel).
enum class Level : int { Trace = 0, Debug = 1, Info = 2, Warn = 3, Error = 4 };

// Parses "trace", "debug", "info", "warn"/"warning", "error" (case-insensitive).
bool parse_level(std::string_view text, Level& out) noexcept;
std::string_view level_name(Level level) noexcept;

// Thread-safe line-oriented log file. Each line carries a timestamp, level
// and source tag. Lines are also sent to the debugger output.
class Logger {
public:
    Logger() = default;
    ~Logger();
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // Opens (truncates) the log file. An existing file is kept as <stem>.old<ext>.
    bool open(const std::filesystem::path& path);
    void close();

    void set_min_level(Level level) noexcept;
    Level min_level() const noexcept;
    bool enabled(Level level) const noexcept;

    void write(Level level, std::string_view tag, std::string_view message);
    void vwrite(Level level, std::string_view tag, const char* fmt, std::va_list args);
    void flush();

private:
    mutable std::mutex mutex_;
    std::FILE* file_ = nullptr;
    Level min_level_ = Level::Info;
};

// The loader-wide logger.
Logger& global();

template <class... Args>
void write(Level level, std::format_string<Args...> fmt, Args&&... args) {
    Logger& logger = global();
    if (logger.enabled(level)) {
        logger.write(level, "loader", std::format(fmt, std::forward<Args>(args)...));
    }
}

template <class... Args> void trace(std::format_string<Args...> fmt, Args&&... args) {
    write(Level::Trace, fmt, std::forward<Args>(args)...);
}
template <class... Args> void debug(std::format_string<Args...> fmt, Args&&... args) {
    write(Level::Debug, fmt, std::forward<Args>(args)...);
}
template <class... Args> void info(std::format_string<Args...> fmt, Args&&... args) {
    write(Level::Info, fmt, std::forward<Args>(args)...);
}
template <class... Args> void warn(std::format_string<Args...> fmt, Args&&... args) {
    write(Level::Warn, fmt, std::forward<Args>(args)...);
}
template <class... Args> void error(std::format_string<Args...> fmt, Args&&... args) {
    write(Level::Error, fmt, std::forward<Args>(args)...);
}

} // namespace sml::log
