#include "pattern.h"

#include <algorithm>
#include <cstring>

namespace sml::pattern {

namespace {

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool matches_at(const std::uint8_t* data, const Pattern& pattern) noexcept {
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (!pattern.wildcard[i] && data[i] != pattern.bytes[i]) {
            return false;
        }
    }
    return true;
}

// Index of the first non-wildcard byte; used as a fast anchor with memchr.
std::size_t anchor_index(const Pattern& pattern) noexcept {
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (!pattern.wildcard[i]) {
            return i;
        }
    }
    return 0;
}

template <class OnMatch>
void scan(std::span<const std::uint8_t> range, const Pattern& pattern, OnMatch&& on_match) {
    const std::size_t n = pattern.size();
    if (n == 0 || range.size() < n) {
        return;
    }
    const std::size_t anchor = anchor_index(pattern);
    const std::uint8_t anchor_byte = pattern.bytes[anchor];
    const std::uint8_t* const first = range.data();
    const std::uint8_t* const last = first + (range.size() - n); // last valid start

    const std::uint8_t* cursor = first;
    while (cursor <= last) {
        const std::size_t remaining = static_cast<std::size_t>(last - cursor) + 1;
        const auto* hit =
            static_cast<const std::uint8_t*>(std::memchr(cursor + anchor, anchor_byte, remaining));
        if (hit == nullptr) {
            return;
        }
        const std::uint8_t* start = hit - anchor;
        if (matches_at(start, pattern) && !on_match(start)) {
            return;
        }
        cursor = start + 1;
    }
}

template <class OnMatch>
void scan_module(const ModuleInfo& module, const Pattern& pattern, OnMatch&& on_match) {
    for (const SectionInfo& section : module.sections) {
        if (!section.executable()) {
            continue;
        }
        for (const MemoryRange& range : readable_ranges(section.begin, section.size)) {
            bool keep_going = true;
            scan({reinterpret_cast<const std::uint8_t*>(range.begin), range.size}, pattern,
                 [&](const std::uint8_t* match) {
                     keep_going = on_match(reinterpret_cast<std::uintptr_t>(match));
                     return keep_going;
                 });
            if (!keep_going) {
                return;
            }
        }
    }
}

} // namespace

std::optional<Pattern> parse(std::string_view text) {
    Pattern pattern;
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == ' ' || c == '\t') {
            ++i;
            continue;
        }
        // Token ends at the next space.
        std::size_t end = i;
        while (end < text.size() && text[end] != ' ' && text[end] != '\t') {
            ++end;
        }
        const std::string_view token = text.substr(i, end - i);
        i = end;

        if (token == "?" || token == "??") {
            pattern.bytes.push_back(0);
            pattern.wildcard.push_back(true);
            continue;
        }
        if (token.size() != 2) {
            return std::nullopt;
        }
        const int hi = hex_value(token[0]);
        const int lo = hex_value(token[1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        pattern.bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
        pattern.wildcard.push_back(false);
    }

    const bool has_fixed_byte =
        std::find(pattern.wildcard.begin(), pattern.wildcard.end(), false) != pattern.wildcard.end();
    if (!has_fixed_byte) {
        return std::nullopt;
    }
    return pattern;
}

const std::uint8_t* find(std::span<const std::uint8_t> range, const Pattern& pattern) noexcept {
    const std::uint8_t* result = nullptr;
    scan(range, pattern, [&](const std::uint8_t* match) {
        result = match;
        return false;
    });
    return result;
}

std::vector<const std::uint8_t*> find_all(std::span<const std::uint8_t> range,
                                          const Pattern& pattern) {
    std::vector<const std::uint8_t*> results;
    scan(range, pattern, [&](const std::uint8_t* match) {
        results.push_back(match);
        return true;
    });
    return results;
}

std::uintptr_t find_in_module(const ModuleInfo& module, const Pattern& pattern) {
    std::uintptr_t result = 0;
    scan_module(module, pattern, [&](std::uintptr_t match) {
        result = match;
        return false;
    });
    return result;
}

std::vector<std::uintptr_t> find_all_in_module(const ModuleInfo& module, const Pattern& pattern) {
    std::vector<std::uintptr_t> results;
    scan_module(module, pattern, [&](std::uintptr_t match) {
        results.push_back(match);
        return true;
    });
    return results;
}

} // namespace sml::pattern
