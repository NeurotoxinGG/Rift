#pragma once

#include "Rift/R6/CodeGen.h"
#include "Rift/Support/Types.h"

#include <span>
#include <string>
#include <vector>

namespace Rift::Runtime {

// One method compiled ahead of time: code whose absolute addresses are relocations against named runtime
// entities, resolved when the image is loaded.
struct ImageMethod {
    std::string key; // owner.name+descriptor
    std::vector<u8> code;        // when built
    std::span<const u8> view;    // when loaded: the code inside the image bytes, which must outlive this
    std::vector<std::string> symbols;
    std::vector<R6::Reloc> relocs;
    std::vector<u32> siteBcis;                       // bytecode index of each call site the frame pc names
    std::vector<std::pair<u32, u32>> callSites;      // return address offset and site of each call
    struct Inlined {
        std::string method; // key
        u32 bci;
        u32 parent;
    };
    std::vector<Inlined> inlined;                    // see FrameInfo::inlined
    std::vector<std::pair<u32, u32>> inlinedSites;   // site and its innermost inlined frame
    std::vector<std::pair<std::string, u64>> checks; // layout facts the code relies on
    u32 literalBase = 0;                             // when built: see R6::CodeStats
    std::vector<std::pair<u32, u32>> literalUses;

    std::span<const u8> Code() const { return view.empty() ? std::span<const u8>(code) : view; }
};

struct Image {
    std::vector<ImageMethod> methods; // when built

    std::vector<u8> Serialize() const;
    // Indexes the methods of bytes, which must outlive the image; each is parsed by LoadMethod when needed.
    bool Deserialize(std::span<const u8> bytes, std::string& error);
    u32 Indexed() const { return u32(m_index.size()); }
    std::string_view IndexedKey(u32 i) const { return m_strings[m_index[i].first]; }
    bool LoadMethod(u32 i, ImageMethod& out) const;

private:
    std::span<const u8> m_bytes;
    std::vector<std::string_view> m_strings;
    std::vector<std::pair<u32, u64>> m_checks;
    std::vector<std::pair<u32, usize>> m_index; // key string and offset of each method
};

} // namespace Rift::Runtime
