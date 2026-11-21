#include "config.h"

#include <charconv>
#include <fstream>
#include <sstream>
#include <system_error>

namespace sml {

namespace {

std::string_view trim(std::string_view s) noexcept {
    constexpr std::string_view kSpace = " \t\r\n";
    const auto first = s.find_first_not_of(kSpace);
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = s.find_last_not_of(kSpace);
    return s.substr(first, last - first + 1);
}

// Removes one pair of surrounding double quotes.
std::string_view unquote(std::string_view value) noexcept {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

// Quotes values that would not survive trimming or unquoting on reload.
std::string quote_if_needed(const std::string& value) {
    const bool needs_quotes =
        !value.empty() && (value.front() == ' ' || value.front() == '\t' || value.back() == ' ' ||
                           value.back() == '\t' || (value.size() >= 2 && value.front() == '"' &&
                                                     value.back() == '"'));
    return needs_quotes ? '"' + value + '"' : value;
}

} // namespace

bool Ini::load(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    parse(buffer.str());
    return true;
}

bool Ini::save(const std::filesystem::path& path) const {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    // Write to a temporary file first so a crash never leaves a truncated file.
    std::filesystem::path temp = path;
    temp += L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        const std::string text = serialize();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) {
            return false;
        }
    }
    std::filesystem::rename(temp, path, ec);
    return !ec;
}

void Ini::parse(std::string_view text) {
    sections_.clear();
    // Skip a UTF-8 byte order mark written by some editors.
    if (text.starts_with("\xEF\xBB\xBF")) {
        text.remove_prefix(3);
    }

    std::string current;
    while (!text.empty()) {
        const auto newline = text.find('\n');
        std::string_view line = trim(text.substr(0, newline));
        text = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);

        if (line.empty() || line.front() == ';' || line.front() == '#') {
            continue;
        }
        if (line.front() == '[') {
            const auto close = line.find(']');
            if (close != std::string_view::npos) {
                current = std::string(trim(line.substr(1, close - 1)));
                section_for_write(current);
            }
            continue;
        }
        const auto equals = line.find('=');
        if (equals == std::string_view::npos) {
            continue;
        }
        const std::string_view key = trim(line.substr(0, equals));
        if (key.empty()) {
            continue;
        }
        set(current, key, unquote(trim(line.substr(equals + 1))));
    }
}

std::string Ini::serialize() const {
    std::string out;
    bool first = true;
    for (const Section& section : sections_) {
        if (section.name.empty() && section.entries.empty()) {
            continue;
        }
        if (!first) {
            out += "\r\n";
        }
        first = false;
        if (!section.name.empty()) {
            out += "[" + section.name + "]\r\n";
        }
        for (const Entry& entry : section.entries) {
            out += entry.key + " = " + quote_if_needed(entry.value) + "\r\n";
        }
    }
    return out;
}

const Ini::Section* Ini::find_section(std::string_view section) const {
    for (const Section& s : sections_) {
        if (iequals(s.name, section)) {
            return &s;
        }
    }
    return nullptr;
}

bool Ini::has_section(std::string_view section) const {
    return find_section(section) != nullptr;
}

std::optional<std::string> Ini::get(std::string_view section, std::string_view key) const {
    if (const Section* s = find_section(section)) {
        for (const Entry& entry : s->entries) {
            if (iequals(entry.key, key)) {
                return entry.value;
            }
        }
    }
    return std::nullopt;
}

std::string Ini::get_string(std::string_view section, std::string_view key,
                            std::string_view fallback) const {
    auto value = get(section, key);
    return value ? *value : std::string(fallback);
}

bool Ini::get_bool(std::string_view section, std::string_view key, bool fallback) const {
    const auto value = get(section, key);
    if (!value) {
        return fallback;
    }
    if (iequals(*value, "1") || iequals(*value, "true") || iequals(*value, "yes") ||
        iequals(*value, "on")) {
        return true;
    }
    if (iequals(*value, "0") || iequals(*value, "false") || iequals(*value, "no") ||
        iequals(*value, "off")) {
        return false;
    }
    return fallback;
}

long long Ini::get_int(std::string_view section, std::string_view key, long long fallback) const {
    const auto value = get(section, key);
    if (!value) {
        return fallback;
    }
    long long result = 0;
    const char* begin = value->data();
    const char* end = begin + value->size();
    int base = 10;
    if (value->size() > 2 && (*value)[0] == '0' && ((*value)[1] == 'x' || (*value)[1] == 'X')) {
        begin += 2;
        base = 16;
    }
    const auto [ptr, ec] = std::from_chars(begin, end, result, base);
    return (ec == std::errc{} && ptr == end) ? result : fallback;
}

void Ini::set(std::string_view section, std::string_view key, std::string_view value) {
    Section& s = section_for_write(section);
    for (Entry& entry : s.entries) {
        if (iequals(entry.key, key)) {
            entry.value = std::string(value);
            return;
        }
    }
    s.entries.push_back({std::string(key), std::string(value)});
}

void Ini::ensure_section(std::string_view section) {
    section_for_write(section);
}

Ini::Section& Ini::section_for_write(std::string_view section) {
    for (Section& s : sections_) {
        if (iequals(s.name, section)) {
            return s;
        }
    }
    sections_.push_back({std::string(section), {}});
    return sections_.back();
}

} // namespace sml
