#pragma once

#include "Rift/Support/Types.h"

#include <span>
#include <vector>

namespace Rift {

// Streaming raw DEFLATE (RFC 1951) encoder. Input is buffered into blocks of up to 64 KB; each block is coded as
// stored, fixed or dynamic Huffman, whichever is smallest. Matching uses hash chains with zlib's per-level effort.
class DeflateEncoder {
public:
    explicit DeflateEncoder(int level = 6, int strategy = 0) { SetParams(level, strategy); }

    // level 0..9 (-1 = 6); strategy 0 default, 1 filtered, 2 Huffman only.
    void SetParams(int level, int strategy);
    void SetDictionary(std::span<const u8> dict);
    void Write(std::span<const u8> in, std::vector<u8>& out);
    // Codes buffered input and byte-aligns the stream with an empty stored block; full also drops the history.
    void Flush(bool full, std::vector<u8>& out);
    void Finish(std::vector<u8>& out);
    void Reset();
    bool HasPending() const { return m_buf.size() > m_hist; }

private:
    struct Token {
        u16 litLen;
        u16 dist;
    };

    void EmitBlock(bool final, std::vector<u8>& out);
    void Tokenize(std::vector<Token>& tokens);
    u32 Longest(u32 pos, u32 end, u32& dist);
    void InsertUpTo(u32 pos, u32 end);
    void PutBits(u32 value, u32 count, std::vector<u8>& out);
    void AlignBits(std::vector<u8>& out);
    void WriteStored(std::span<const u8> data, bool final, std::vector<u8>& out);

    std::vector<u8> m_buf; // history (up to 32 KB) followed by input not yet coded
    u32 m_hist = 0;
    std::vector<i32> m_head;
    std::vector<i32> m_prev;
    u32 m_inserted = 0;
    u64 m_bits = 0;
    u32 m_bitCount = 0;
    int m_level = 6;
    int m_strategy = 0;
    u32 m_maxChain = 128;
    u32 m_nice = 128;
    bool m_lazy = true;
};

std::vector<u8> Deflate(std::span<const u8> in, int level = 6);

} // namespace Rift
