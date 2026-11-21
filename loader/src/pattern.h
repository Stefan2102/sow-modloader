#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "module.h"

// Byte signatures for locating code that moves between game builds.
//
// Text form: hex bytes separated by spaces, "?" or "??" for any byte,
// e.g. "48 8B 05 ?? ?? ?? ?? E8". Matching starts at the first byte.
namespace sml::pattern {

struct Pattern {
    std::vector<std::uint8_t> bytes;
    std::vector<bool> wildcard;

    std::size_t size() const noexcept { return bytes.size(); }
};

// Returns nullopt for malformed text, an empty pattern, or a pattern made
// only of wildcards.
std::optional<Pattern> parse(std::string_view text);

// First match in the range, or nullptr.
const std::uint8_t* find(std::span<const std::uint8_t> range, const Pattern& pattern) noexcept;

// All matches in the range, in address order. Overlapping matches are reported.
std::vector<const std::uint8_t*> find_all(std::span<const std::uint8_t> range,
                                          const Pattern& pattern);

// Searches the readable parts of the module's executable sections.
std::uintptr_t find_in_module(const ModuleInfo& module, const Pattern& pattern);
std::vector<std::uintptr_t> find_all_in_module(const ModuleInfo& module, const Pattern& pattern);

} // namespace sml::pattern
