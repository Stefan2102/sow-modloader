#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "module.h"

// Fingerprints of a module's executable code, used to check when the game's
// protected code has finished unpacking: if the fingerprint taken at
// game-ready equals the one taken later, the code plugins were told to scan
// was already final.
//
// Only pages that are executable and not writable are fingerprinted. Some
// sections of the game hold code and writable global data together; the
// data changes all the time and says nothing about the code, so writable
// pages are counted but not compared.
namespace sml::code_check {

struct SectionDigest {
    std::string name;
    std::size_t code_bytes = 0;     // executable, not writable: fingerprinted
    std::size_t writable_bytes = 0; // writable: not compared
    std::uint64_t hash = 0;
    bool complete = true; // false if part of the code faulted while reading
};

struct Snapshot {
    std::vector<SectionDigest> sections;
    double milliseconds = 0;
};

enum class Verdict {
    Unchanged,    // all compared code identical
    Changed,      // some compared code differs
    Inconclusive, // nothing could be compared
};

struct Comparison {
    Verdict verdict = Verdict::Inconclusive;
    std::size_t compared_bytes = 0;
    std::size_t unchecked_bytes = 0; // writable bytes in executable sections
    std::vector<std::string> lines;  // one human-readable line per section
};

// Hashes [begin, begin + size). Returns false, leaving *hash partial, if the
// memory faults while being read (its protection can change at any time).
bool hash_range(const void* begin, std::size_t size, std::uint64_t* hash) noexcept;

// Fingerprints every section the module's headers mark as executable.
Snapshot take(const ModuleInfo& module);

Comparison compare(const Snapshot& before, const Snapshot& after);

} // namespace sml::code_check
