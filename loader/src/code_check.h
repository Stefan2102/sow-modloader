#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "module.h"

// Fingerprints of a module's executable code, used to confirm that the game
// code plugins scan at game-ready does not change afterwards.
//
// Only pages that are executable and not writable are fingerprinted. Some
// sections of the game hold code and writable global data together; the
// data changes all the time and says nothing about the code, so writable
// pages are counted but not compared. Each page is hashed on its own so
// that pages patched by hooks can be left out of a comparison.
namespace sml::code_check {

struct PageDigest {
    std::uintptr_t begin = 0;
    std::size_t size = 0;
    std::uint64_t hash = 0;
    bool complete = true; // false if the page faulted while being read
};

struct SectionDigest {
    std::string name;
    std::size_t code_bytes = 0;     // executable, not writable: fingerprinted
    std::size_t writable_bytes = 0; // writable: not compared
    std::vector<PageDigest> pages;  // ascending addresses
};

struct Snapshot {
    std::vector<SectionDigest> sections;
    double milliseconds = 0;
};

// Address range left out of a comparison, e.g. bytes patched by a hook.
struct Range {
    std::uintptr_t begin = 0;
    std::size_t size = 0;
};

enum class Verdict {
    Unchanged,    // all compared code identical
    Changed,      // some compared code differs
    Inconclusive, // nothing could be compared
};

struct Comparison {
    Verdict verdict = Verdict::Inconclusive;
    std::size_t compared_bytes = 0;
    std::size_t masked_bytes = 0;    // in pages touched by a masked range
    std::size_t unchecked_bytes = 0; // writable bytes in executable sections
    std::vector<std::string> lines;  // one human-readable line per section
};

// Hashes [begin, begin + size). Returns false, leaving *hash partial, if the
// memory faults while being read (its protection can change at any time).
bool hash_range(const void* begin, std::size_t size, std::uint64_t* hash) noexcept;

// Fingerprints every section the module's headers mark as executable.
Snapshot take(const ModuleInfo& module);

// Compares two snapshots page by page. Pages overlapping a `masked` range
// are skipped and counted as masked.
Comparison compare(const Snapshot& before, const Snapshot& after,
                   std::span<const Range> masked = {});

} // namespace sml::code_check
