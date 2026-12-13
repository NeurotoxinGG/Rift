#include "Rift/Link/Linker.h"

#include "Rift/Runtime/Interpreter.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <unordered_map>

namespace Rift::Link {

using namespace Runtime;

namespace {

struct PairHash {
    usize operator()(const std::pair<u32, u64>& p) const { return std::hash<u64>()(p.second * 0x9e3779b97f4a7c15ull ^ p.first); }
};

template <typename T> void Append(std::vector<u8>& out, const std::vector<T>& v) {
    out.resize((out.size() + 7) & ~usize(7), 0);
    usize at = out.size();
    out.resize(at + v.size() * sizeof(T));
    if (!v.empty())
        std::memcpy(out.data() + at, v.data(), v.size() * sizeof(T));
}

} // namespace

bool Linker::Layout(const Image& image, std::string& err) {
    std::vector<char> strings;
    std::unordered_map<std::string, u32> stringIndex;
    auto str = [&](std::string_view s) {
        auto [it, fresh] = stringIndex.emplace(std::string(s), u32(strings.size()));
        if (fresh) {
            strings.insert(strings.end(), s.begin(), s.end());
            strings.push_back(0);
        }
        return it->second;
    };
    std::unordered_map<std::string, u32> slotIndex;
    std::vector<u32> slotNames;
    std::unordered_map<std::pair<u32, u64>, u32, PairHash> checkIndex;
    std::vector<LinkedCheck> checks;
    std::vector<LinkedMethod> methods;
    std::vector<u32> slotRefs, checkRefs, callReturns, inlinedSites;
    std::vector<u16> sites, callSites, inlinedFrames;
    std::vector<Runtime::LinkedInlined> inlined;
    methods.reserve(image.methods.size());
    for (const ImageMethod& im : image.methods) {
        LinkedMethod lm{};
        lm.key = str(im.key);
        text.resize((text.size() + 15) & ~usize(15), 0xcc);
        lm.code = u32(text.size());
        std::span<const u8> code = im.Code();
        // Slots for the method's symbols: shared by name, except a method's own entities.
        lm.slots = u32(slotRefs.size());
        lm.slotCount = u32(im.symbols.size());
        for (const std::string& sym : im.symbols) {
            u32 slot;
            if (sym.starts_with("self:")) {
                slot = u32(slotNames.size());
                slotNames.push_back(str(sym));
            } else if (auto it = slotIndex.find(sym); it != slotIndex.end()) {
                slot = it->second;
            } else {
                slot = u32(slotNames.size());
                slotNames.push_back(str(sym));
                slotIndex.emplace(sym, slot);
            }
            slotRefs.push_back(slot);
        }
        u32 base = lm.code;
        u32 literals = im.literalBase;
        std::vector<i32> literalSlot;
        if (literals)
            literalSlot.assign((code.size() - literals) / 8, -1);
        std::vector<u8> out(code.begin(), code.end());
        for (const R6::Reloc& r : im.relocs) {
            u32 slot = slotRefs[lm.slots + r.sym];
            if (literals && r.offset >= literals) {
                literalSlot[(r.offset - literals) / 8] = i32(slot);
                continue;
            }
            u32 o = r.offset;
            if (o < 2 || (out[o - 2] & 0xfe) != 0x48 || out[o - 1] < 0xb8 || out[o - 1] > 0xbf) {
                err = std::format("{}: relocation at {} is not a 64-bit move", im.key, o);
                return false;
            }
            u32 reg = u32(out[o - 1] - 0xb8) | u32(out[o - 2] & 1) << 3;
            out[o - 2] = u8(0x48 | (reg >> 3) << 2);
            out[o - 1] = 0x8b;
            out[o] = u8(0x05 | (reg & 7) << 3);
            out[o + 5] = 0x0f;
            out[o + 6] = 0x1f;
            out[o + 7] = 0x00;
            m_fixups.push_back({base + o + 1, slot});
        }
        bool allRelocated = true;
        for (i32 s : literalSlot)
            allRelocated &= s >= 0;
        for (auto [at, index] : im.literalUses)
            if (literalSlot[index] >= 0)
                m_fixups.push_back({base + at, u32(literalSlot[index])});
        if (literals && allRelocated)
            out.resize(literals);
        lm.size = u32(out.size());
        text.insert(text.end(), out.begin(), out.end());
        lm.calls = u32(callReturns.size());
        lm.callCount = u32(im.callSites.size());
        for (auto [ret, site] : im.callSites) {
            callReturns.push_back(ret);
            callSites.push_back(u16(std::min<u32>(site, Runtime::FrameInfo::ExplicitSite)));
        }
        lm.sites = u32(sites.size());
        lm.siteCount = u32(im.siteBcis.size());
        for (u32 bci : im.siteBcis)
            sites.push_back(u16(bci));
        // Inlined frames name their parents in 16 bits: a method with more of them keeps none.
        bool frames = im.inlined.size() <= 0xffff;
        lm.inlined = u32(inlined.size());
        lm.inlinedCount = frames ? u32(im.inlined.size()) : 0;
        for (usize i = 0; frames && i < im.inlined.size(); ++i)
            inlined.push_back({str(im.inlined[i].method), u16(im.inlined[i].bci), u16(im.inlined[i].parent)});
        lm.inlinedSites = u32(inlinedSites.size());
        lm.inlinedSiteCount = frames ? u32(im.inlinedSites.size()) : 0;
        for (usize i = 0; frames && i < im.inlinedSites.size(); ++i) {
            auto [site, frame] = im.inlinedSites[i];
            inlinedSites.push_back(site);
            inlinedFrames.push_back(u16(frame));
        }
        // The executable carries the classes and the runtime the code was compiled against, so layouts cannot
        // change under it: only the CPU it runs on can.
        lm.checks = u32(checkRefs.size());
        for (auto& [name, value] : im.checks) {
            if (name != "cpu")
                continue;
            ++lm.checkCount;
            std::pair<u32, u64> key{str(name), value};
            auto [it, fresh] = checkIndex.emplace(key, u32(checks.size()));
            if (fresh)
                checks.push_back({key.first, 0, value});
            checkRefs.push_back(it->second);
        }
        methods.push_back(lm);
    }
    // Methods in key order: the runtime finds them by binary search without sorting anything.
    std::sort(methods.begin(), methods.end(), [&](const LinkedMethod& a, const LinkedMethod& b) {
        return std::string_view(strings.data() + a.key) < std::string_view(strings.data() + b.key);
    });
    slotCount = u32(slotNames.size());
    LinkedHeader h{LinkedMagic, LinkedVersion, u32(methods.size()), slotCount, u32(slotRefs.size()), u32(sites.size()),
                   u32(checks.size()), u32(checkRefs.size()), u32(strings.size()), u32(callReturns.size()),
                   u32(inlined.size()), u32(inlinedSites.size())};
    if (std::getenv("RIFT_IMAGE_STATS")) {
        auto kb = [](usize n) { return unsigned(n >> 10); };
        std::fprintf(stderr,
                     "linked metadata KiB: methods %u, slot names %u, slot refs %u, sites %u, calls %u, inlined %u, "
                     "inlined sites %u, strings %u\n",
                     kb(methods.size() * sizeof(LinkedMethod)), kb(slotNames.size() * 4), kb(slotRefs.size() * 4),
                     kb(sites.size() * 2), kb(callReturns.size() * 6), kb(inlined.size() * sizeof(Runtime::LinkedInlined)),
                     kb(inlinedSites.size() * 6), kb(strings.size()));
    }
    metadata.resize(sizeof h);
    std::memcpy(metadata.data(), &h, sizeof h);
    Append(metadata, methods);
    Append(metadata, slotNames);
    Append(metadata, slotRefs);
    Append(metadata, sites);
    Append(metadata, checks);
    Append(metadata, checkRefs);
    Append(metadata, callReturns);
    Append(metadata, callSites);
    Append(metadata, inlined);
    Append(metadata, inlinedSites);
    Append(metadata, inlinedFrames);
    Append(metadata, strings);
    return true;
}

void Linker::Patch(u32 textRva, u32 tableRva) {
    for (const Fixup& f : m_fixups) {
        i32 disp = i32(i64(tableRva) + i64(f.slot) * 8 - (i64(textRva) + f.at + 4));
        std::memcpy(text.data() + f.at, &disp, 4);
    }
}

} // namespace Rift::Link
