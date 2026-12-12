#pragma once

#include "Rift/Support/MappedFile.h"
#include "Rift/Support/Types.h"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Rift {

struct ZipEntry {
    std::string_view name;
    u64 compressedSize;
    u64 uncompressedSize;
    u64 localHeaderOffset;
    u32 crc;
    u16 method;
};

class ZipArchive {
public:
    bool Open(const std::string& path);
    bool OpenMemory(std::vector<u8> data);

    std::span<const ZipEntry> Entries() const { return m_entries; }
    const ZipEntry* Find(std::string_view name) const;
    bool Extract(const ZipEntry& e, std::vector<u8>& out) const;
    const std::string& Error() const { return m_error; }

private:
    bool Index();
    bool ParseDirectory();

    std::vector<u8> m_owned;
    MappedFile m_file;
    std::span<const u8> m_data;
    std::vector<ZipEntry> m_entries;
    std::string m_error;
};

u32 Crc32(const u8* data, usize size, u32 crc = 0);

} // namespace Rift
