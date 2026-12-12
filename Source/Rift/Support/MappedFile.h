#pragma once

#include "Rift/Support/Types.h"

#include <span>
#include <string>

namespace Rift {

// A read-only view of a whole file. Its pages are file-backed, so they are shared and cost no private memory.
class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile();
    MappedFile(MappedFile&& o) noexcept;
    MappedFile& operator=(MappedFile&& o) noexcept;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    bool Open(const std::string& path);
    std::span<const u8> Bytes() const { return {m_data, m_size}; }

private:
    void Close();

    const u8* m_data = nullptr;
    usize m_size = 0;
};

} // namespace Rift
