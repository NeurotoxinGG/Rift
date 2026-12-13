#pragma once

#include "Rift/Support/Types.h"

#include <span>
#include <string>
#include <vector>

namespace Rift::Link {

// A section added to a runtime executable. Pointers lists the offsets of 8-byte fields holding addresses at the
// executable's preferred base, which the loader moves with the image.
struct PeSection {
    enum Kind : u8 { Code, ReadOnly, ReadWrite };
    std::string name; // at most 8 characters
    Kind kind = ReadOnly;
    std::vector<u8> bytes;
    u32 zeroTail = 0; // bytes after the contents that start zeroed
    std::vector<u32> pointers;
    u32 rva = 0; // set by Plan
};

// Adds sections to a PE32+ executable. Plan places them after its last section, so their contents can refer to
// one another by address before Write puts them in.
class PeImage {
public:
    bool Load(std::span<const u8> exe, std::string& error);
    u64 ImageBase() const { return m_imageBase; }
    // Fills in each section's rva from the sizes of its contents.
    bool Plan(std::span<PeSection> sections, std::string& error);
    bool Write(const std::string& path, std::span<const PeSection> sections, std::string& error);

private:
    std::vector<u8> m_exe;
    usize m_fileHeader = 0, m_opt = 0, m_table = 0;
    u16 m_sections = 0;
    u32 m_sectionAlign = 0, m_fileAlign = 0, m_headersSize = 0, m_nextRva = 0;
    u64 m_imageBase = 0;
    u32 m_relocRva = 0; // where the combined base relocation table goes
};

} // namespace Rift::Link
