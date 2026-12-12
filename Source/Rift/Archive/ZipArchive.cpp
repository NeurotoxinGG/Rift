#include "Rift/Archive/ZipArchive.h"

#include "Rift/Archive/Inflate.h"
#include "Rift/Support/ByteReader.h"
#include "Rift/Support/File.h"

#include <algorithm>
#include <array>

namespace Rift {

namespace {

constexpr u32 LocalSig = 0x04034b50;
constexpr u32 CentralSig = 0x02014b50;
constexpr u32 EndSig = 0x06054b50;
constexpr u32 End64Sig = 0x06064b50;
constexpr u32 End64LocatorSig = 0x07064b50;

constexpr auto CrcTable = [] {
    std::array<std::array<u32, 256>, 8> t{};
    for (u32 i = 0; i < 256; ++i) {
        u32 c = i;
        for (int k = 0; k < 8; ++k)
            c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        t[0][i] = c;
    }
    for (u32 i = 0; i < 256; ++i)
        for (u32 s = 1; s < 8; ++s)
            t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xff];
    return t;
}();

} // namespace

u32 Crc32(const u8* p, usize n, u32 crc) {
    crc = ~crc;
    while (n >= 8) {
        u32 a = crc ^ (u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24);
        crc = CrcTable[7][a & 0xff] ^ CrcTable[6][(a >> 8) & 0xff] ^ CrcTable[5][(a >> 16) & 0xff] ^
              CrcTable[4][a >> 24] ^ CrcTable[3][p[4]] ^ CrcTable[2][p[5]] ^ CrcTable[1][p[6]] ^ CrcTable[0][p[7]];
        p += 8;
        n -= 8;
    }
    while (n--)
        crc = CrcTable[0][(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return ~crc;
}

bool ZipArchive::Open(const std::string& path) {
    if (!m_file.Open(path)) {
        m_error = "cannot read " + path;
        return false;
    }
    m_owned.clear();
    m_data = m_file.Bytes();
    return Index();
}

bool ZipArchive::OpenMemory(std::vector<u8> data) {
    m_owned = std::move(data);
    m_data = m_owned;
    return Index();
}

bool ZipArchive::Index() {
    m_entries.clear();
    if (!ParseDirectory())
        return false;
    std::sort(m_entries.begin(), m_entries.end(), [](const ZipEntry& a, const ZipEntry& b) { return a.name < b.name; });
    return true;
}

bool ZipArchive::ParseDirectory() {
    usize size = m_data.size();
    if (size < 22) {
        m_error = "not a zip archive";
        return false;
    }
    usize floor = size > 0xffff + 22 ? size - 0xffff - 22 : 0;
    usize eocd = usize(-1);
    for (usize i = size - 22 + 1; i-- > floor;) {
        if (m_data[i] == 0x50 && m_data[i + 1] == 0x4b && m_data[i + 2] == 5 && m_data[i + 3] == 6) {
            eocd = i;
            break;
        }
    }
    if (eocd == usize(-1)) {
        m_error = "missing end of central directory";
        return false;
    }
    ByteReader r(m_data.data(), size);
    r.Seek(eocd + 10);
    u64 count = r.Le2();
    u64 dirSize = r.Le4();
    u64 dirOffset = r.Le4();
    if ((count == 0xffff || dirOffset == 0xffffffff) && eocd >= 20) {
        r.Seek(eocd - 20);
        if (r.Le4() == End64LocatorSig) {
            r.Skip(4);
            u64 lo = r.Le4();
            u64 end64 = lo | u64(r.Le4()) << 32;
            r.Seek(usize(end64));
            if (r.Le4() == End64Sig) {
                r.Skip(28);
                count = r.Le4() | u64(r.Le4()) << 32;
                dirSize = r.Le4() | u64(r.Le4()) << 32;
                dirOffset = r.Le4() | u64(r.Le4()) << 32;
            }
        }
    }
    (void)dirSize;
    r.Seek(usize(dirOffset));
    m_entries.reserve(usize(count));
    for (u64 i = 0; i < count; ++i) {
        if (r.Le4() != CentralSig) {
            m_error = "corrupt central directory";
            return false;
        }
        r.Skip(6);
        ZipEntry e{};
        e.method = r.Le2();
        r.Skip(4);
        e.crc = r.Le4();
        e.compressedSize = r.Le4();
        e.uncompressedSize = r.Le4();
        u16 nameLen = r.Le2();
        u16 extraLen = r.Le2();
        u16 commentLen = r.Le2();
        r.Skip(8);
        e.localHeaderOffset = r.Le4();
        auto name = r.Bytes(nameLen);
        e.name = {reinterpret_cast<const char*>(name.data()), name.size()};
        usize extraEnd = r.Offset() + extraLen;
        while (r.Offset() + 4 <= extraEnd) {
            u16 id = r.Le2();
            u16 len = r.Le2();
            usize next = r.Offset() + len;
            if (id == 1) {
                auto read64 = [&] { return r.Le4() | u64(r.Le4()) << 32; };
                if (e.uncompressedSize == 0xffffffff)
                    e.uncompressedSize = read64();
                if (e.compressedSize == 0xffffffff)
                    e.compressedSize = read64();
                if (e.localHeaderOffset == 0xffffffff)
                    e.localHeaderOffset = read64();
            }
            r.Seek(next);
        }
        r.Seek(extraEnd + commentLen);
        if (!r.Ok()) {
            m_error = "truncated central directory";
            return false;
        }
        m_entries.push_back(e);
    }
    return true;
}

const ZipEntry* ZipArchive::Find(std::string_view name) const {
    auto it = std::lower_bound(m_entries.begin(), m_entries.end(), name,
                               [](const ZipEntry& e, std::string_view n) { return e.name < n; });
    return it != m_entries.end() && it->name == name ? &*it : nullptr;
}

bool ZipArchive::Extract(const ZipEntry& e, std::vector<u8>& out) const {
    ByteReader r(m_data.data(), m_data.size());
    r.Seek(usize(e.localHeaderOffset));
    if (r.Le4() != LocalSig)
        return false;
    r.Skip(22);
    u16 nameLen = r.Le2();
    u16 extraLen = r.Le2();
    r.Skip(usize(nameLen) + extraLen);
    auto payload = r.Bytes(usize(e.compressedSize));
    if (!r.Ok())
        return false;
    out.resize(usize(e.uncompressedSize));
    if (e.method == 0) {
        if (payload.size() != out.size())
            return false;
        std::copy(payload.begin(), payload.end(), out.begin());
    } else if (e.method == 8) {
        if (Inflate(payload, out.data(), out.size()) != InflateResult::Ok)
            return false;
    } else {
        return false;
    }
    return Crc32(out.data(), out.size()) == e.crc;
}

} // namespace Rift
