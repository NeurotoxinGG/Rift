#pragma once

#include "Rift/Support/Types.h"

#include <cstring>
#include <span>
#include <string>
#include <string_view>

namespace Rift::Runtime {

// The metadata of an executable whose compiled code is linked into its own sections. Code runs in place; every
// address it needs is read from a slot of the executable's address table, which a method fills on its first call.
// Names and checks are shared by all methods; each method lists the slots and checks it uses.
struct LinkedMethod {
    u32 key;       // string offset
    u32 code;      // offset in the code section
    u32 size;
    u32 calls, callCount;
    u32 slots, slotCount;
    u32 sites, siteCount;
    u32 checks, checkCount;
    u32 inlined, inlinedCount;          // inlined frames
    u32 inlinedSites, inlinedSiteCount; // sites inside inlined code, ascending, with their innermost frame
};

struct LinkedInlined {
    u32 method; // string offset of its key
    u16 bci;
    u16 parent;
};

struct LinkedCheck {
    u32 name;
    u32 pad;
    u64 value;
};

struct LinkedHeader {
    u32 magic, version;
    u32 methods, slots, slotRefs, sites, checks, checkRefs, stringBytes, calls, inlined, inlinedSites;
};

constexpr u32 LinkedMagic = 0x4b4e4c52; // RLNK
constexpr u32 LinkedVersion = 6;

class LinkedImage {
public:
    static bool Is(std::span<const u8> b) {
        u32 magic = 0;
        if (b.size() >= 4)
            std::memcpy(&magic, b.data(), 4);
        return magic == LinkedMagic;
    }

    bool Parse(std::span<const u8> b, std::string& err) {
        if (b.size() < sizeof(LinkedHeader)) {
            err = "truncated linked image";
            return false;
        }
        LinkedHeader h;
        std::memcpy(&h, b.data(), sizeof h);
        if (h.magic != LinkedMagic || h.version != LinkedVersion) {
            err = "linked image version mismatch";
            return false;
        }
        usize at = sizeof h;
        bool ok = true;
        auto take = [&]<typename T>(std::span<const T>& out, u32 n) {
            at = (at + 7) & ~usize(7);
            if (at + usize(n) * sizeof(T) > b.size()) {
                ok = false;
                return;
            }
            out = {reinterpret_cast<const T*>(b.data() + at), n};
            at += usize(n) * sizeof(T);
        };
        take(methods, h.methods);
        take(slotNames, h.slots);
        take(slotRefs, h.slotRefs);
        take(sites, h.sites);
        take(checks, h.checks);
        take(checkRefs, h.checkRefs);
        take(callReturns, h.calls);
        take(callSites, h.calls);
        take(inlined, h.inlined);
        take(inlinedSites, h.inlinedSites);
        take(inlinedFrames, h.inlinedSites);
        std::span<const char> strings;
        take(strings, h.stringBytes);
        m_strings = strings.data();
        if (!ok)
            err = "truncated linked image";
        return ok;
    }

    std::string_view Str(u32 off) const { return m_strings + off; }

    std::span<const LinkedMethod> methods;
    std::span<const u32> slotNames; // string of each slot's symbol
    std::span<const u32> slotRefs;
    std::span<const u16> sites;
    std::span<const LinkedCheck> checks;
    std::span<const u32> checkRefs;
    std::span<const u32> callReturns;
    std::span<const u16> callSites;
    std::span<const LinkedInlined> inlined;
    std::span<const u32> inlinedSites;
    std::span<const u16> inlinedFrames;

private:
    const char* m_strings = nullptr;
};

} // namespace Rift::Runtime
