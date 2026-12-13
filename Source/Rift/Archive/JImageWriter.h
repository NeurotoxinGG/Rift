#pragma once

#include "Rift/Support/Types.h"

#include <string>
#include <vector>

namespace Rift {

struct JImageEntry {
    std::string module;
    std::string path; // module-less, e.g. "jdk/internal/icu/impl/data/icudt74b/nfkc.nrm"
    std::vector<u8> bytes;
};

// A module image the class library's own reader opens: uncompressed resources under a perfect hash of their full
// names, with an empty /packages directory.
std::vector<u8> WriteJImage(u32 version, const std::vector<JImageEntry>& entries);

} // namespace Rift
