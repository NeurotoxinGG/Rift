#include "Rift/Archive/JImage.h"

#include "Rift/Support/File.h"

#include <cstring>

namespace Rift {

namespace {

constexpr u32 Magic = 0xcafedada;

enum : u8 { AttrEnd, AttrModule, AttrParent, AttrBase, AttrExtension, AttrOffset, AttrCompressed, AttrUncompressed };

u32 Le4(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return v;
}

} // namespace

std::string_view JImage::String(u32 offset) const {
    if (offset >= m_stringsSize)
        return {};
    auto* p = reinterpret_cast<const char*>(m_data.data() + m_stringsOffset + offset);
    return {p, strnlen(p, m_stringsSize - offset)};
}

bool JImage::Open(const std::string& path) {
    if (!m_file.Open(path)) {
        m_error = "cannot read " + path;
        return false;
    }
    m_data = m_file.Bytes();
    if (m_data.size() < 28 || Le4(m_data.data()) != Magic) {
        m_error = "not a jimage: " + path;
        return false;
    }
    const u8* h = m_data.data();
    u32 version = Le4(h + 4);
    if (version >> 16 != 1) {
        m_error = "unsupported jimage version";
        return false;
    }
    u32 tableLength = Le4(h + 16);
    u32 locationsSize = Le4(h + 20);
    u32 stringsSize = Le4(h + 24);
    usize offsetsOffset = 28 + usize(tableLength) * 4;
    usize locationsOffset = offsetsOffset + usize(tableLength) * 4;
    m_stringsOffset = locationsOffset + locationsSize;
    m_stringsSize = stringsSize;
    m_indexSize = m_stringsOffset + stringsSize;
    if (m_indexSize > m_data.size()) {
        m_error = "truncated jimage index";
        return false;
    }
    m_index.reserve(tableLength);
    for (u32 i = 0; i < tableLength; ++i) {
        u32 off = Le4(m_data.data() + offsetsOffset + usize(i) * 4);
        if (off >= locationsSize)
            continue;
        const u8* p = m_data.data() + locationsOffset + off;
        const u8* end = m_data.data() + m_stringsOffset;
        u64 attrs[8] = {};
        while (p < end && *p >> 3 != AttrEnd) {
            u8 kind = *p >> 3;
            u32 len = (*p & 7) + 1;
            ++p;
            u64 v = 0;
            for (u32 k = 0; k < len && p < end; ++k)
                v = v << 8 | *p++;
            if (kind < 8)
                attrs[kind] = v;
        }
        std::string_view module = String(u32(attrs[AttrModule]));
        if (module.empty() || module == "modules" || module == "packages")
            continue;
        std::string name(String(u32(attrs[AttrParent])));
        if (!name.empty())
            name += '/';
        name += String(u32(attrs[AttrBase]));
        std::string_view ext = String(u32(attrs[AttrExtension]));
        if (!ext.empty())
            name.append(".").append(ext);
        Location loc{attrs[AttrOffset], attrs[AttrCompressed], attrs[AttrUncompressed], module};
        if (name == "module-info.class")
            m_moduleInfos.emplace(std::string(module), loc);
        m_index.emplace(std::move(name), loc);
    }
    return true;
}

bool JImage::Read(std::string_view path, std::vector<u8>& out) const {
    auto it = m_index.find(std::string(path));
    if (it == m_index.end())
        return false;
    return ReadLocation(it->second, out);
}

bool JImage::ReadLocation(const Location& loc, std::vector<u8>& out) const {
    if (loc.compressed)
        return false;
    usize start = m_indexSize + usize(loc.offset);
    if (start + loc.uncompressed > m_data.size())
        return false;
    out.assign(m_data.begin() + start, m_data.begin() + start + usize(loc.uncompressed));
    return true;
}

} // namespace Rift
