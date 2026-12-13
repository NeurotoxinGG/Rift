#include "Rift/Link/PeImage.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>

namespace Rift::Link {

namespace {

template <typename T> T Get(std::span<const u8> b, usize at) {
    T v;
    std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}
template <typename T> void Put(std::vector<u8>& b, usize at, T v) { std::memcpy(b.data() + at, &v, sizeof(T)); }

u32 AlignUp(u32 v, u32 a) { return (v + a - 1) / a * a; }

constexpr u32 DirBaseReloc = 5;
constexpr u32 DirSecurity = 4;

u32 Characteristics(PeSection::Kind k) {
    switch (k) {
    case PeSection::Code:
        return 0x60000020; // code, execute, read
    case PeSection::ReadOnly:
        return 0x40000040; // initialized data, read
    case PeSection::ReadWrite:
        return 0xC0000040; // initialized data, read, write
    }
    return 0x40000040;
}

} // namespace

bool PeImage::Load(std::span<const u8> exe, std::string& error) {
    m_exe.assign(exe.begin(), exe.end());
    if (m_exe.size() < 0x40 || Get<u16>(m_exe, 0) != 0x5a4d) {
        error = "runtime is not a PE file";
        return false;
    }
    u32 pe = Get<u32>(m_exe, 0x3c);
    if (Get<u32>(m_exe, pe) != 0x4550) {
        error = "runtime is not a PE file";
        return false;
    }
    m_fileHeader = pe + 4;
    m_sections = Get<u16>(m_exe, m_fileHeader + 2);
    u16 optSize = Get<u16>(m_exe, m_fileHeader + 16);
    m_opt = m_fileHeader + 20;
    if (Get<u16>(m_exe, m_opt) != 0x20b) {
        error = "runtime is not PE32+";
        return false;
    }
    m_imageBase = Get<u64>(m_exe, m_opt + 24);
    m_sectionAlign = Get<u32>(m_exe, m_opt + 32);
    m_fileAlign = Get<u32>(m_exe, m_opt + 36);
    m_headersSize = Get<u32>(m_exe, m_opt + 60);
    m_table = m_opt + optSize;
    m_nextRva = 0;
    for (u16 i = 0; i < m_sections; ++i) {
        usize h = m_table + usize(i) * 40;
        m_nextRva = std::max(m_nextRva, AlignUp(Get<u32>(m_exe, h + 12) +
                                                    std::max(Get<u32>(m_exe, h + 8), Get<u32>(m_exe, h + 16)),
                                                m_sectionAlign));
    }
    return true;
}

bool PeImage::Plan(std::span<PeSection> sections, std::string& error) {
    // One more header for the combined base relocations.
    if (m_table + (usize(m_sections) + sections.size() + 1) * 40 > m_headersSize) {
        error = "no room for the section headers";
        return false;
    }
    u32 rva = m_nextRva;
    for (PeSection& s : sections) {
        if (s.name.size() > 8) {
            error = "section name too long: " + s.name;
            return false;
        }
        s.rva = rva;
        rva = AlignUp(rva + std::max<u32>(1, u32(s.bytes.size()) + s.zeroTail), m_sectionAlign);
    }
    m_relocRva = rva;
    return true;
}

bool PeImage::Write(const std::string& path, std::span<const PeSection> sections, std::string& error) {
    std::vector<u8> exe = m_exe;
    // The runtime's own base relocations, then those of the new sections, page by page.
    std::vector<u8> relocs;
    u32 dirRva = Get<u32>(exe, m_opt + 112 + DirBaseReloc * 8), dirSize = Get<u32>(exe, m_opt + 112 + DirBaseReloc * 8 + 4);
    if (dirSize) {
        for (u16 i = 0; i < m_sections; ++i) {
            usize h = m_table + usize(i) * 40;
            u32 va = Get<u32>(exe, h + 12), raw = Get<u32>(exe, h + 20), rawSize = Get<u32>(exe, h + 16);
            if (dirRva >= va && dirRva + dirSize <= va + rawSize) {
                relocs.assign(exe.begin() + raw + (dirRva - va), exe.begin() + raw + (dirRva - va) + dirSize);
                break;
            }
        }
    }
    std::map<u32, std::vector<u16>> pages;
    for (const PeSection& s : sections)
        for (u32 off : s.pointers) {
            u32 at = s.rva + off;
            pages[at & ~0xfffu].push_back(u16(0xa000 | (at & 0xfff))); // IMAGE_REL_BASED_DIR64
        }
    for (auto& [page, entries] : pages) {
        if (entries.size() % 2)
            entries.push_back(0); // IMAGE_REL_BASED_ABSOLUTE pads the block to 4 bytes
        usize at = relocs.size();
        relocs.resize(at + 8 + entries.size() * 2);
        Put<u32>(relocs, at, page);
        Put<u32>(relocs, at + 4, u32(8 + entries.size() * 2));
        std::memcpy(relocs.data() + at + 8, entries.data(), entries.size() * 2);
    }
    exe.resize(AlignUp(u32(exe.size()), m_fileAlign), 0);
    usize header = m_table + usize(m_sections) * 40;
    auto add = [&](const std::string& name, u32 rva, std::span<const u8> bytes, u32 virtualSize, u32 flags) {
        u32 raw = u32(exe.size());
        u32 rawSize = AlignUp(u32(bytes.size()), m_fileAlign);
        exe.insert(exe.end(), bytes.begin(), bytes.end());
        exe.resize(usize(raw) + rawSize, 0);
        std::memset(exe.data() + header, 0, 40);
        std::memcpy(exe.data() + header, name.data(), name.size());
        Put<u32>(exe, header + 8, virtualSize);
        Put<u32>(exe, header + 12, rva);
        Put<u32>(exe, header + 16, bytes.empty() ? 0 : rawSize);
        Put<u32>(exe, header + 20, bytes.empty() ? 0 : raw);
        Put<u32>(exe, header + 36, flags);
        header += 40;
    };
    for (const PeSection& s : sections)
        add(s.name, s.rva, s.bytes, std::max<u32>(1, u32(s.bytes.size()) + s.zeroTail), Characteristics(s.kind));
    add(".rreloc", m_relocRva, relocs, std::max<u32>(1, u32(relocs.size())), 0x42000040); // discardable data
    Put<u16>(exe, m_fileHeader + 2, u16(m_sections + sections.size() + 1));
    Put<u32>(exe, m_opt + 56, AlignUp(m_relocRva + std::max<u32>(1, u32(relocs.size())), m_sectionAlign)); // SizeOfImage
    Put<u32>(exe, m_opt + 64, 0); // checksum
    Put<u32>(exe, m_opt + 112 + DirBaseReloc * 8, m_relocRva);
    Put<u32>(exe, m_opt + 112 + DirBaseReloc * 8 + 4, u32(relocs.size()));
    // The certificate table no longer covers the file.
    Put<u32>(exe, m_opt + 112 + DirSecurity * 8, 0);
    Put<u32>(exe, m_opt + 112 + DirSecurity * 8 + 4, 0);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(exe.data()), std::streamsize(exe.size()));
    if (!out) {
        error = "cannot write " + path;
        return false;
    }
    return true;
}

} // namespace Rift::Link
