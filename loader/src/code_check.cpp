#include "code_check.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>

namespace sml::code_check {

namespace {

constexpr std::uint64_t kOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kPrime = 0x100000001b3ull;

// FNV-1a over 8-byte words, then the remaining bytes. Kept free of objects
// with destructors so it can run under __try.
void hash_words(const std::uint8_t* data, std::size_t size, std::uint64_t* hash) {
    std::uint64_t h = *hash;
    std::size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        std::uint64_t word;
        std::memcpy(&word, data + i, sizeof(word));
        h = (h ^ word) * kPrime;
    }
    for (; i < size; ++i) {
        h = (h ^ data[i]) * kPrime;
    }
    *hash = h;
}

} // namespace

bool hash_range(const void* begin, std::size_t size, std::uint64_t* hash) noexcept {
    __try {
        hash_words(static_cast<const std::uint8_t*>(begin), size, hash);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                        GetExceptionCode() == EXCEPTION_GUARD_PAGE
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

namespace {

std::size_t page_size() {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
}

bool overlaps(const PageDigest& page, std::span<const Range> masked) {
    for (const Range& range : masked) {
        if (range.begin < page.begin + page.size && page.begin < range.begin + range.size) {
            return true;
        }
    }
    return false;
}

} // namespace

Snapshot take(const ModuleInfo& module) {
    const auto started = std::chrono::steady_clock::now();
    const std::size_t page = page_size();
    Snapshot snapshot;
    for (const SectionInfo& section : module.sections) {
        if (!section.executable()) {
            continue;
        }
        SectionDigest digest;
        digest.name = section.name;
        for (const MemoryRegion& region : memory_regions(section.begin, section.size)) {
            if (!region.readable) {
                continue;
            }
            if (region.writable) {
                digest.writable_bytes += region.size;
                continue;
            }
            if (!region.executable) {
                continue;
            }
            for (std::size_t offset = 0; offset < region.size; offset += page) {
                PageDigest digest_page;
                digest_page.begin = region.begin + offset;
                digest_page.size = std::min(page, region.size - offset);
                digest_page.hash = kOffsetBasis;
                digest_page.complete = hash_range(reinterpret_cast<const void*>(digest_page.begin),
                                                  digest_page.size, &digest_page.hash);
                digest.pages.push_back(digest_page);
            }
            digest.code_bytes += region.size;
        }
        snapshot.sections.push_back(std::move(digest));
    }
    snapshot.milliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
            .count();
    return snapshot;
}

Comparison compare(const Snapshot& before, const Snapshot& after, std::span<const Range> masked) {
    Comparison result;
    bool changed = false;

    for (const SectionDigest& now : after.sections) {
        const SectionDigest* then = nullptr;
        for (const SectionDigest& candidate : before.sections) {
            if (candidate.name == now.name) {
                then = &candidate;
                break;
            }
        }
        std::string state;
        std::size_t section_masked = 0;
        if (then == nullptr) {
            state = "new section";
            changed = true;
        } else if (then->code_bytes != now.code_bytes || then->pages.size() != now.pages.size()) {
            state = std::format("read-only code bytes {} -> {}", then->code_bytes, now.code_bytes);
            changed = true;
        } else if (now.code_bytes == 0) {
            state = "no read-only code to compare";
        } else {
            bool incomplete = false;
            bool differs = false;
            std::size_t compared = 0;
            for (std::size_t i = 0; i < now.pages.size(); ++i) {
                const PageDigest& a = then->pages[i];
                const PageDigest& b = now.pages[i];
                if (a.begin != b.begin || a.size != b.size) {
                    differs = true;
                    continue;
                }
                if (overlaps(b, masked)) {
                    section_masked += b.size;
                    continue;
                }
                if (!a.complete || !b.complete) {
                    incomplete = true;
                } else if (a.hash != b.hash) {
                    differs = true;
                } else {
                    compared += b.size;
                }
            }
            if (incomplete) {
                state = "code could not be read completely";
                changed = true;
            } else if (differs) {
                state = "code changed";
                changed = true;
            } else if (compared == 0) {
                state = "no read-only code to compare";
            } else {
                state = "code unchanged";
                result.compared_bytes += compared;
            }
        }
        result.masked_bytes += section_masked;
        result.unchecked_bytes += now.writable_bytes;
        std::string line =
            std::format("{:<8} {:>10} code bytes, {}", now.name, now.code_bytes, state);
        if (section_masked != 0) {
            line += std::format("; {} bytes in hooked pages not compared", section_masked);
        }
        if (now.writable_bytes != 0) {
            line += std::format("; {} writable bytes not compared", now.writable_bytes);
        }
        result.lines.push_back(std::move(line));
    }

    result.verdict = changed ? Verdict::Changed
                             : (result.compared_bytes != 0 ? Verdict::Unchanged
                                                           : Verdict::Inconclusive);
    return result;
}

} // namespace sml::code_check
