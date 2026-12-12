#pragma once

#include "Rift/Support/MappedFile.h"
#include "Rift/Support/Types.h"

#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Rift {

class JImage {
public:
    bool Open(const std::string& path);

    // Looks up a resource by its module-less path, e.g. "java/lang/Object.class".
    bool Read(std::string_view path, std::vector<u8>& out) const;
    template <typename F> void ForEach(F&& f) const {
        for (const auto& [name, loc] : m_index)
            f(std::string_view(name));
    }
    const std::string& Error() const { return m_error; }

private:
    struct Location {
        u64 offset;
        u64 compressed;
        u64 uncompressed;
    };

    std::string_view String(u32 offset) const;

    MappedFile m_file;
    std::span<const u8> m_data;
    usize m_indexSize = 0;
    usize m_stringsOffset = 0;
    usize m_stringsSize = 0;
    std::unordered_map<std::string, Location> m_index;
    std::string m_error;
};

} // namespace Rift
