#include "module.h"

#include <algorithm>

namespace sml {

namespace {

bool is_readable(const MEMORY_BASIC_INFORMATION& mbi) noexcept {
    if (mbi.State != MEM_COMMIT) {
        return false;
    }
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & kReadable) != 0;
}

} // namespace

bool query_module(HMODULE module, ModuleInfo& out) {
    out = {};
    if (module == nullptr) {
        return false;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }

    out.handle = module;
    out.base = base;
    out.size = nt->OptionalHeader.SizeOfImage;

    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        SectionInfo info;
        const char* name = reinterpret_cast<const char*>(section->Name);
        info.name.assign(name, strnlen(name, IMAGE_SIZEOF_SHORT_NAME));
        info.begin = base + section->VirtualAddress;
        info.size = section->Misc.VirtualSize != 0 ? section->Misc.VirtualSize
                                                   : section->SizeOfRawData;
        info.characteristics = section->Characteristics;
        out.sections.push_back(std::move(info));
    }
    return true;
}

std::vector<MemoryRegion> memory_regions(std::uintptr_t begin, std::size_t size) {
    constexpr DWORD kWritable =
        PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    constexpr DWORD kExecutable =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

    std::vector<MemoryRegion> regions;
    const std::uintptr_t end = begin + size;
    std::uintptr_t cursor = begin;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        const auto region_begin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const std::uintptr_t region_end = std::min(region_begin + mbi.RegionSize, end);
        if (region_end <= cursor) {
            break;
        }
        if (mbi.State == MEM_COMMIT) {
            MemoryRegion region;
            region.begin = cursor;
            region.size = region_end - cursor;
            region.readable = is_readable(mbi);
            region.writable = region.readable && (mbi.Protect & kWritable) != 0;
            region.executable = region.readable && (mbi.Protect & kExecutable) != 0;
            regions.push_back(region);
        }
        cursor = region_end;
    }
    return regions;
}

std::vector<MemoryRange> readable_ranges(std::uintptr_t begin, std::size_t size) {
    std::vector<MemoryRange> ranges;
    const std::uintptr_t end = begin + size;
    std::uintptr_t cursor = begin;

    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        const auto region_begin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const std::uintptr_t region_end = std::min(region_begin + mbi.RegionSize, end);
        if (region_end <= cursor) {
            break;
        }

        if (is_readable(mbi)) {
            if (!ranges.empty() && ranges.back().begin + ranges.back().size == cursor) {
                ranges.back().size += region_end - cursor;
            } else {
                ranges.push_back({cursor, region_end - cursor});
            }
        }
        cursor = region_end;
    }
    return ranges;
}

} // namespace sml
