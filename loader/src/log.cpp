#include "log.h"

#include <windows.h>

#include <cstdio>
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
    std::lock_guard lock(open_mutex_);
    close();

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (std::filesystem::exists(path, ec)) {
        std::filesystem::path previous = path;
        previous.replace_extension(L".old" + path.extension().wstring());
        std::filesystem::rename(path, previous, ec);
    }

    // Truncate, then reopen with append-only access: every WriteFile then
    // lands at the end of the file atomically. Shared read access lets the
    // log be followed while the game runs.
    HANDLE created = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (created == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(created);
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    file_.store(file, std::memory_order_release);
    return true;
}

void Logger::close() noexcept {
    if (void* file = file_.exchange(nullptr, std::memory_order_acq_rel)) {
        CloseHandle(file);
    }
}

void Logger::set_min_level(Level level) noexcept {
    min_level_.store(level, std::memory_order_relaxed);
}

Level Logger::min_level() const noexcept {
    return min_level_.load(std::memory_order_relaxed);
}

bool Logger::enabled(Level level) const noexcept {
    return level >= min_level();
}

void Logger::write(Level level, std::string_view tag, std::string_view message) {
    if (!enabled(level)) {
        return;
    }
    const std::string line =
        std::format("[{}] [{:<5}] [{}] {}\n", timestamp(), level_name(level), tag, message);
    if (IsDebuggerPresent()) {
        OutputDebugStringA(line.c_str());
    }
    if (void* file = file_.load(std::memory_order_acquire)) {
        DWORD written = 0;
        WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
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

Logger& global() {
    static Logger* const logger = new Logger();
    return *logger;
}

} // namespace sml::log
