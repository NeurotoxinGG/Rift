#pragma once

#include "Rift/Support/Types.h"

#include <span>
#include <vector>

namespace Rift {

enum class InflateResult : u8 { Ok, BadData, Truncated, SizeMismatch };

InflateResult Inflate(std::span<const u8> in, u8* out, usize outSize);
InflateResult Inflate(std::span<const u8> in, std::vector<u8>& out);
// Decodes a complete stream of unknown size; consumed receives the bytes read from in.
InflateResult Inflate(std::span<const u8> in, std::vector<u8>& out, usize& consumed);

// Resumable decoder for input that arrives in pieces. It pulls input bits only as needed, so the bytes after the end
// of the stream stay unread, and it keeps 32 KB of history plus the output not yet taken.
class InflateStream {
public:
    enum class Status : u8 { Progress, Done, NeedDictionary, Error };

    explicit InflateStream(bool zlib);
    ~InflateStream();
    InflateStream(const InflateStream&) = delete;
    InflateStream& operator=(const InflateStream&) = delete;

    // Decodes from in until the input runs out, the stream ends or enough output is waiting; returns bytes read.
    usize Feed(std::span<const u8> in, Status& status);
    std::span<const u8> Pending() const { return {m_win.data() + m_taken, m_len - m_taken}; }
    void Take(usize n);
    bool Finished() const { return m_state == Done && m_taken == m_len; }
    // zlib's adler field: the dictionary's Adler-32 while one is awaited, else the Adler-32 of the output so far (a
    // raw stream keeps none and reports 1).
    u32 Adler() const { return m_state == DictWait ? m_dictId : zlibMode ? m_sum : 1; }
    // A preset dictionary: a zlib stream takes the one its header names once Feed reports NeedDictionary; a raw stream
    // takes one while no output is waiting. Returns false for a dictionary the stream cannot take.
    bool SetDictionary(std::span<const u8> dict);
    const bool zlibMode;

private:
    struct Tables;
    enum State : u8 {
        ZHeader, DictId, DictWait, BlockHeader, StoredLen, StoredCopy, TableCounts, TableCl, TableLens,
        Lit, LenBits, Dist, DistBits, Trailer, Done, Bad
    };

    bool Pull();
    bool Need(u32 n);
    u32 Bits(u32 n);
    bool DecodeSym(const void* table, u32& sym);
    void Reserve(usize n);
    bool Copy(u32 dist, u32 len);
    void FastCodes();
    void Check();
    bool OutputFull() const { return m_len - m_taken >= (256u << 10); }

    State m_state;
    const u8* m_next = nullptr;
    usize m_avail = 0;
    u64 m_hold = 0;
    u32 m_bits = 0;
    bool m_final = false;
    u32 m_stored = 0;
    u32 m_hlit = 0, m_hdist = 0, m_hclen = 0, m_index = 0;
    u32 m_length = 0, m_extra = 0, m_sym = 0;
    u32 m_adler = 1;
    u32 m_sum = 1;
    u32 m_dictId = 0;
    usize m_checked = 0;
    u8 m_lens[320] = {};
    std::vector<u8> m_win;
    usize m_len = 0;
    usize m_taken = 0;
    Tables* m_tables;
};

} // namespace Rift
