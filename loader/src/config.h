#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "text.h"

namespace sml {

// Small INI document: [sections] with key = value pairs.
//  - Section and key lookup is case-insensitive; original spelling is kept.
//  - Lines starting with ';' or '#' are comments.
//  - Values are trimmed. A value wrapped in double quotes keeps everything
//    between the quotes, including leading and trailing spaces; values
//    that need it are written back quoted.
//  - Keys before the first section belong to the unnamed section "".
//  - Order of sections and keys is preserved. Saving writes the current
//    contents back; comments are not preserved.
class Ini {
public:
    struct Entry {
        std::string key;
        std::string value;
    };
    struct Section {
        std::string name;
        std::vector<Entry> entries;
    };

    bool load(const std::filesystem::path& path);
    bool save(const std::filesystem::path& path) const;

    void parse(std::string_view text);
    std::string serialize() const;

    std::optional<std::string> get(std::string_view section, std::string_view key) const;
    std::string get_string(std::string_view section, std::string_view key,
                           std::string_view fallback) const;
    bool get_bool(std::string_view section, std::string_view key, bool fallback) const;
    long long get_int(std::string_view section, std::string_view key, long long fallback) const;

    void set(std::string_view section, std::string_view key, std::string_view value);
    bool has_section(std::string_view section) const;
    // Creates an empty section if it does not exist yet.
    void ensure_section(std::string_view section);

    const std::vector<Section>& sections() const noexcept { return sections_; }
    const Section* find_section(std::string_view section) const;

private:
    Section& section_for_write(std::string_view section);

    std::vector<Section> sections_;
};

} // namespace sml
