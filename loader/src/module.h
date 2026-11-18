#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sml {

struct SectionInfo {
    std::string name;
    std::uintptr_t begin = 0;
    std::size_t size = 0;
    DWORD characteristics = 0;

    bool executable() const noexcept { return (characteristics & IMAGE_SCN_MEM_EXECUTE) != 0; }
};

struct ModuleInfo {
    HMODULE handle = nullptr;
    std::uintptr_t base = 0;
    std::size_t size = 0;
    std::vector<SectionInfo> sections;
};

// Reads the PE headers of a loaded module. Returns false if the module is
// null or its headers are not a valid PE32+ image.
bool query_module(HMODULE module, ModuleInfo& out);

// A contiguous, committed and readable memory range.
struct MemoryRange {
    std::uintptr_t begin = 0;
    std::size_t size = 0;
};

// A committed region of memory with uniform protection, clipped to the
// queried range.
struct MemoryRegion {
    std::uintptr_t begin = 0;
    std::size_t size = 0;
    bool readable = false;
    bool writable = false;
    bool executable = false;
};

// Lists the committed regions in [begin, begin + size) with their current
// protection. Guard and no-access pages are reported as not readable.
std::vector<MemoryRegion> memory_regions(std::uintptr_t begin, std::size_t size);

// Splits [begin, begin + size) into the readable parts, merging adjacent
// readable regions. Guarded, no-access and uncommitted pages are skipped,
// so scanning never faults on memory a protector left inaccessible.
std::vector<MemoryRange> readable_ranges(std::uintptr_t begin, std::size_t size);

} // namespace sml
