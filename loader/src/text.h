#pragma once

#include <string>
#include <string_view>

namespace sml {

// ASCII case-insensitive comparison.
bool iequals(std::string_view a, std::string_view b) noexcept;
bool iless(std::string_view a, std::string_view b) noexcept;

// UTF-16 <-> UTF-8. Invalid input yields an empty string.
std::string to_utf8(std::wstring_view text);
std::wstring to_wide(std::string_view text);

} // namespace sml
