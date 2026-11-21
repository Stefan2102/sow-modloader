#pragma once

#include <atomic>
#include <cstdarg>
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
// and source tag, and is also sent to an attached debugger.
//
// Writing takes no lock: the file is opened for appending, so each line is
// one WriteFile call that the system appends atomically. A line is in the
// file as soon as write returns, so it survives a crash of the game without
// any flushing. Because no lock is ever held, a thread killed while writing
// (at process exit) cannot block anyone else.
class Logger {
public:
    Logger() = default;
    ~Logger();
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // Opens (truncates) the log file. An existing file is kept as <stem>.old<ext>.
    bool open(const std::filesystem::path& path);
    void close() noexcept;

    void set_min_level(Level level) noexcept;
    Level min_level() const noexcept;
    bool enabled(Level level) const noexcept;

    void write(Level level, std::string_view tag, std::string_view message);
    void vwrite(Level level, std::string_view tag, const char* fmt, std::va_list args);

private:
    std::mutex open_mutex_; // open/close only, never taken by write
    std::atomic<void*> file_{nullptr};
    std::atomic<Level> min_level_{Level::Info};
};

// The loader-wide logger. It is never destroyed: it must stay usable from
// any thread until the process is gone, and a destructor running in the
// DLL's process-detach would be the one place left that could block.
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
