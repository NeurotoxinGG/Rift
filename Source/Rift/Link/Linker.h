#pragma once

#include "Rift/Runtime/Image.h"
#include "Rift/Runtime/LinkedImage.h"

#include <string>
#include <vector>

namespace Rift::Link {

// Lays an image's methods out as one code section that reads every relocated address from an address table: a
// relocated move becomes a RIP-relative load and a relocated literal's uses read the table instead.
class Linker {
public:
    bool Layout(const Runtime::Image& image, std::string& err);
    // Points the code at the table once the sections have addresses.
    void Patch(u32 textRva, u32 tableRva);

    std::vector<u8> text;
    u32 slotCount = 0;
    std::vector<u8> metadata;

private:
    struct Fixup {
        u32 at;   // disp32 offset in text
        u32 slot;
    };
    std::vector<Fixup> m_fixups;
};

} // namespace Rift::Link
