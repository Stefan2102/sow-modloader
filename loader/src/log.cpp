#include "log.h"

#include <windows.h>

#include <string>
#include <system_error>

#include "text.h"

namespace sml::log {

namespace {

std::string timestamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}", t.wYear, t.wMonth, t.wDay,
                       t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
}

} // namespace

bool parse_level(std::string_view text, Level& out) noexcept {
    struct Entry {
        std::string_view name;
        Level level;
    };
    static constexpr Entry kEntries[] = {
        {"trace", Level::Trace}, {"debug", Level::Debug}, {"info", Level::Info},
        {"warn", Level::Warn},   {"warning", Level::Warn}, {"error", Level::Error},
    };
    for (const Entry& entry : kEntries) {
        if (iequals(text, entry.name)) {
            out = entry.level;
            return true;
        }
    }
    return false;
}

std::string_view level_name(Level level) noexcept {
    switch (level) {
    case Level::Trace: return "TRACE";
    case Level::Debug: return "DEBUG";
    case Level::Info: return "INFO";
    case Level::Warn: return "WARN";
    case Level::Error: return "ERROR";
    }
    return "?";
}

Logger::~Logger() {
    close();
}

bool Logger::open(const std::filesystem::path& path) {
    std::lock_guard lock(mutex_);
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (std::filesystem::exists(path, ec)) {
        std::filesystem::path previous = path;
        previous.replace_extension(L".old" + path.extension().wstring());
        std::filesystem::rename(path, previous, ec);
    }

    // Shared read access lets the log be followed while the game runs.
    file_ = _wfsopen(path.c_str(), L"wb", _SH_DENYWR);
    return file_ != nullptr;
}

void Logger::close() {
    std::lock_guard lock(mutex_);
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

void Logger::set_min_level(Level level) noexcept {
    std::lock_guard lock(mutex_);
    min_level_ = level;
}

Level Logger::min_level() const noexcept {
    std::lock_guard lock(mutex_);
    return min_level_;
}

bool Logger::enabled(Level level) const noexcept {
    return level >= min_level();
}

void Logger::write(Level level, std::string_view tag, std::string_view message) {
    if (!enabled(level)) {
        return;
    }
    std::string line =
        std::format("[{}] [{:<5}] [{}] {}\n", timestamp(), level_name(level), tag, message);

    std::lock_guard lock(mutex_);
    OutputDebugStringA(line.c_str());
    if (file_ != nullptr) {
        std::fwrite(line.data(), 1, line.size(), file_);
        // Every line is flushed so the log can be followed live (plugins log
        // from worker threads that may stay quiet for minutes) and so the
        // last lines survive a crash. Log volume is low enough for this.
        std::fflush(file_);
    }
}

void Logger::vwrite(Level level, std::string_view tag, const char* fmt, std::va_list args) {
    if (!enabled(level) || fmt == nullptr) {
        return;
    }
    std::va_list copy;
    va_copy(copy, args);
    const int len = std::vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (len < 0) {
        write(level, tag, "<invalid format string>");
        return;
    }
    std::string message(static_cast<std::size_t>(len) + 1, '\0');
    std::vsnprintf(message.data(), message.size(), fmt, args);
    message.resize(static_cast<std::size_t>(len));
    write(level, tag, message);
}

void Logger::flush() {
    std::lock_guard lock(mutex_);
    if (file_ != nullptr) {
        std::fflush(file_);
    }
}

Logger& global() {
    static Logger logger;
    return logger;
}

} // namespace sml::log
