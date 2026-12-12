#include "Rift/Archive/Deflate.h"

#include <algorithm>
#include <cstring>

namespace Rift {

namespace {

constexpr u32 WindowSize = 32768;
constexpr u32 BlockSize = 64 << 10;
constexpr u32 HashBits = 15;
constexpr u32 MaxMatch = 258;
constexpr u32 MinMatch = 3;

constexpr u16 LenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                             31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr u8 LenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr u16 DistBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,    65,    97,    129,
                              193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr u8 DistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
constexpr u8 ClOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

struct Tables {
    u8 lenCode[MaxMatch + 1];
    u8 distLow[512];  // distance - 1 < 512
    u8 distHigh[256]; // (distance - 1) >> 7
    Tables() {
        for (u32 c = 0; c < 29; ++c)
            for (u32 l = LenBase[c]; l < (c == 28 ? 259u : LenBase[c] + (1u << LenExtra[c])) && l <= MaxMatch; ++l)
                lenCode[l] = u8(c);
        lenCode[MaxMatch] = 28;
        for (u32 c = 0; c < 30; ++c)
            for (u32 d = DistBase[c]; d < DistBase[c] + (1u << DistExtra[c]) && d <= WindowSize; ++d) {
                if (d - 1 < 512)
                    distLow[d - 1] = u8(c);
                distHigh[(d - 1) >> 7] = u8(c);
            }
    }
    u32 DistCode(u32 d) const { return d <= 512 ? distLow[d - 1] : distHigh[(d - 1) >> 7]; }
};

const Tables& T() {
    static const Tables t;
    return t;
}

u32 Reverse(u32 code, u32 len) {
    u32 r = 0;
    for (u32 i = 0; i < len; ++i, code >>= 1)
        r = (r << 1) | (code & 1);
    return r;
}

// Huffman code lengths limited to maxLen, most frequent symbols getting the shortest codes.
void BuildLengths(const u32* freq, u32 n, u32 maxLen, u8* lens) {
    std::fill(lens, lens + n, u8(0));
    std::vector<u32> syms;
    for (u32 i = 0; i < n; ++i)
        if (freq[i])
            syms.push_back(i);
    if (syms.empty())
        return;
    if (syms.size() == 1) {
        lens[syms[0]] = 1;
        return;
    }
    std::sort(syms.begin(), syms.end(), [&](u32 a, u32 b) { return freq[a] != freq[b] ? freq[a] < freq[b] : a < b; });
    usize m = syms.size();
    std::vector<u64> weight(2 * m);
    std::vector<u32> parent(2 * m, 0);
    for (usize i = 0; i < m; ++i)
        weight[i] = freq[syms[i]];
    usize leaf = 0, inner = m, next = m;
    auto take = [&]() {
        if (leaf < m && (inner >= next || weight[leaf] <= weight[inner]))
            return leaf++;
        return inner++;
    };
    for (; next < 2 * m - 1; ++next) {
        usize a = take(), b = take();
        weight[next] = weight[a] + weight[b];
        parent[a] = parent[b] = u32(next);
    }
    std::vector<u32> depth(2 * m - 1, 0);
    for (usize i = 2 * m - 2; i-- > 0;)
        depth[i] = depth[parent[i]] + 1;
    u32 count[64] = {};
    for (usize i = 0; i < m; ++i)
        ++count[std::min<u32>(depth[i], 63)];
    for (u32 l = maxLen + 1; l < 64; ++l) {
        count[maxLen] += count[l];
        count[l] = 0;
    }
    u64 total = 0;
    for (u32 l = 1; l <= maxLen; ++l)
        total += u64(count[l]) << (maxLen - l);
    while (total > (u64(1) << maxLen)) {
        --count[maxLen];
        for (u32 l = maxLen - 1; l > 0; --l)
            if (count[l]) {
                --count[l];
                count[l + 1] += 2;
                break;
            }
        --total;
    }
    // syms is ascending by frequency: the rarest take the longest codes.
    usize k = 0;
    for (u32 l = maxLen; l >= 1; --l)
        for (u32 c = 0; c < count[l]; ++c)
            lens[syms[k++]] = u8(l);
}

void Canonical(const u8* lens, u32 n, u16* codes) {
    u32 count[16] = {}, next[16] = {};
    for (u32 i = 0; i < n; ++i)
        ++count[lens[i]];
    count[0] = 0;
    u32 code = 0;
    for (u32 l = 1; l < 16; ++l) {
        code = (code + count[l - 1]) << 1;
        next[l] = code;
    }
    for (u32 i = 0; i < n; ++i)
        codes[i] = lens[i] ? u16(Reverse(next[lens[i]]++, lens[i])) : 0;
}

struct ClSym {
    u8 sym;
    u8 extra;
};

void RunLengths(const u8* lens, u32 n, std::vector<ClSym>& out) {
    for (u32 i = 0; i < n;) {
        u8 l = lens[i];
        u32 run = 1;
        while (i + run < n && lens[i + run] == l)
            ++run;
        i += run;
        if (l == 0) {
            while (run >= 11) {
                u32 r = std::min<u32>(run, 138);
                out.push_back({18, u8(r - 11)});
                run -= r;
            }
            if (run >= 3) {
                out.push_back({17, u8(run - 3)});
                run = 0;
            }
        } else {
            out.push_back({l, 0});
            --run;
            while (run >= 3) {
                u32 r = std::min<u32>(run, 6);
                out.push_back({16, u8(r - 3)});
                run -= r;
            }
        }
        while (run--)
            out.push_back({l, 0});
    }
}

u8 FixedLitLen(u32 s) { return s < 144 ? 8 : s < 256 ? 9 : s < 280 ? 7 : 8; }

} // namespace

void DeflateEncoder::SetParams(int level, int strategy) {
    if (level < 0 || level > 9)
        level = 6;
    m_level = level;
    m_strategy = strategy;
    static constexpr struct {
        u16 chain, nice;
        bool lazy;
    } effort[10] = {{0, 0, false},    {4, 8, false},    {8, 16, false},   {16, 32, false},  {16, 16, true},
                    {32, 32, true},   {128, 128, true}, {256, 128, true}, {1024, 258, true}, {4096, 258, true}};
    m_maxChain = effort[level].chain;
    m_nice = effort[level].nice;
    m_lazy = effort[level].lazy;
}

void DeflateEncoder::Reset() {
    m_buf.clear();
    m_hist = 0;
    m_bits = 0;
    m_bitCount = 0;
}

void DeflateEncoder::SetDictionary(std::span<const u8> dict) {
    if (dict.size() > WindowSize)
        dict = dict.subspan(dict.size() - WindowSize);
    m_buf.assign(dict.begin(), dict.end());
    m_hist = u32(m_buf.size());
}

void DeflateEncoder::PutBits(u32 value, u32 count, std::vector<u8>& out) {
    m_bits |= u64(value) << m_bitCount;
    m_bitCount += count;
    while (m_bitCount >= 8) {
        out.push_back(u8(m_bits));
        m_bits >>= 8;
        m_bitCount -= 8;
    }
}

void DeflateEncoder::AlignBits(std::vector<u8>& out) {
    if (m_bitCount)
        out.push_back(u8(m_bits));
    m_bits = 0;
    m_bitCount = 0;
}

void DeflateEncoder::WriteStored(std::span<const u8> data, bool final, std::vector<u8>& out) {
    do {
        usize n = std::min<usize>(data.size(), 65535);
        bool last = final && n == data.size();
        PutBits(last, 1, out);
        PutBits(0, 2, out);
        AlignBits(out);
        out.push_back(u8(n));
        out.push_back(u8(n >> 8));
        out.push_back(u8(~n));
        out.push_back(u8(~n >> 8));
        out.insert(out.end(), data.begin(), data.begin() + n);
        data = data.subspan(n);
    } while (!data.empty());
}

void DeflateEncoder::Write(std::span<const u8> in, std::vector<u8>& out) {
    while (!in.empty()) {
        usize room = BlockSize - (m_buf.size() - m_hist);
        usize n = std::min(room, in.size());
        m_buf.insert(m_buf.end(), in.begin(), in.begin() + n);
        in = in.subspan(n);
        if (m_buf.size() - m_hist >= BlockSize)
            EmitBlock(false, out);
    }
}

void DeflateEncoder::Flush(bool full, std::vector<u8>& out) {
    if (HasPending())
        EmitBlock(false, out);
    WriteStored({}, false, out);
    if (full) {
        m_buf.clear();
        m_hist = 0;
    }
}

void DeflateEncoder::Finish(std::vector<u8>& out) {
    EmitBlock(true, out);
    AlignBits(out);
}

void DeflateEncoder::InsertUpTo(u32 pos, u32 end) {
    for (; m_inserted < pos; ++m_inserted) {
        if (m_inserted + MinMatch > end)
            continue;
        const u8* p = m_buf.data() + m_inserted;
        u32 h = ((u32(p[0]) << 10) ^ (u32(p[1]) << 5) ^ p[2]) & ((1u << HashBits) - 1);
        m_prev[m_inserted] = m_head[h];
        m_head[h] = i32(m_inserted);
    }
}

u32 DeflateEncoder::Longest(u32 pos, u32 end, u32& dist) {
    if (pos + MinMatch > end)
        return 0;
    const u8* p = m_buf.data() + pos;
    u32 h = ((u32(p[0]) << 10) ^ (u32(p[1]) << 5) ^ p[2]) & ((1u << HashBits) - 1);
    u32 limit = std::min(MaxMatch, end - pos);
    u32 best = MinMatch - 1;
    u32 chain = m_maxChain;
    for (i32 cand = m_head[h]; cand >= 0 && chain--; cand = m_prev[u32(cand)]) {
        u32 d = pos - u32(cand);
        if (d > WindowSize)
            break;
        const u8* q = m_buf.data() + cand;
        if (q[best] != p[best] || q[0] != p[0])
            continue;
        u32 len = 0;
        while (len < limit && q[len] == p[len])
            ++len;
        if (len > best) {
            best = len;
            dist = d;
            if (len >= m_nice || len == limit)
                break;
        }
    }
    return best >= MinMatch ? best : 0;
}

void DeflateEncoder::Tokenize(std::vector<Token>& tokens) {
    u32 end = u32(m_buf.size());
    if (m_strategy == 2 || m_maxChain == 0) {
        for (u32 i = m_hist; i < end; ++i)
            tokens.push_back({m_buf[i], 0});
        return;
    }
    m_head.assign(usize(1) << HashBits, -1);
    m_prev.assign(end, -1);
    m_inserted = 0;
    InsertUpTo(m_hist, end);
    u32 i = m_hist;
    while (i < end) {
        InsertUpTo(i, end);
        u32 dist = 0;
        u32 len = Longest(i, end, dist);
        if (len && m_lazy && len < m_nice && i + 1 < end) {
            InsertUpTo(i + 1, end);
            u32 dist2 = 0;
            u32 len2 = Longest(i + 1, end, dist2);
            if (len2 > len) {
                tokens.push_back({m_buf[i], 0});
                ++i;
                continue;
            }
        }
        if (len == MinMatch && dist > 4096)
            len = 0;
        if (len) {
            tokens.push_back({u16(len), u16(dist)});
            i += len;
        } else {
            tokens.push_back({m_buf[i], 0});
            ++i;
        }
    }
}

void DeflateEncoder::EmitBlock(bool final, std::vector<u8>& out) {
    std::span<const u8> raw(m_buf.data() + m_hist, m_buf.size() - m_hist);
    if (m_level == 0) {
        WriteStored(raw, final, out);
    } else {
        std::vector<Token> tokens;
        tokens.reserve(raw.size());
        Tokenize(tokens);
        const Tables& tb = T();
        u32 litFreq[286] = {}, distFreq[30] = {};
        for (const Token& tk : tokens) {
            if (tk.dist) {
                ++litFreq[257 + tb.lenCode[tk.litLen]];
                ++distFreq[tb.DistCode(tk.dist)];
            } else {
                ++litFreq[tk.litLen];
            }
        }
        litFreq[256] = 1;
        u8 litLens[286], distLens[30];
        BuildLengths(litFreq, 286, 15, litLens);
        bool anyDist = std::any_of(distFreq, distFreq + 30, [](u32 f) { return f != 0; });
        if (!anyDist)
            distFreq[0] = 1;
        BuildLengths(distFreq, 30, 15, distLens);

        u32 hlit = 286, hdist = 30;
        while (hlit > 257 && litLens[hlit - 1] == 0)
            --hlit;
        while (hdist > 1 && distLens[hdist - 1] == 0)
            --hdist;
        u8 all[316];
        std::memcpy(all, litLens, hlit);
        std::memcpy(all + hlit, distLens, hdist);
        std::vector<ClSym> cl;
        RunLengths(all, hlit + hdist, cl);
        u32 clFreq[19] = {};
        for (const ClSym& c : cl)
            ++clFreq[c.sym];
        u8 clLens[19];
        BuildLengths(clFreq, 19, 7, clLens);
        u32 hclen = 19;
        while (hclen > 4 && clLens[ClOrder[hclen - 1]] == 0)
            --hclen;

        u64 dynBits = 3 + 5 + 5 + 4 + 3 * hclen, fixBits = 3;
        for (const ClSym& c : cl)
            dynBits += clLens[c.sym] + (c.sym == 16 ? 2 : c.sym == 17 ? 3 : c.sym == 18 ? 7 : 0);
        for (u32 s = 0; s < 286; ++s) {
            u64 extra = s > 256 ? LenExtra[s - 257] : 0;
            dynBits += u64(litFreq[s]) * (litLens[s] + extra);
            fixBits += u64(litFreq[s]) * (FixedLitLen(s) + extra);
        }
        if (anyDist)
            for (u32 s = 0; s < 30; ++s) {
                dynBits += u64(distFreq[s]) * (distLens[s] + DistExtra[s]);
                fixBits += u64(distFreq[s]) * (5 + DistExtra[s]);
            }
        u64 storedBits = (raw.size() + 5 * (raw.size() / 65535 + 1)) * 8 + 7;

        if (storedBits <= dynBits && storedBits <= fixBits) {
            WriteStored(raw, final, out);
        } else {
            u16 litCodes[288], distCodes[30];
            u8 fixLit[288], fixDist[30];
            const u8* useLit = litLens;
            const u8* useDist = distLens;
            PutBits(final, 1, out);
            if (fixBits <= dynBits) {
                PutBits(1, 2, out);
                for (u32 s = 0; s < 288; ++s)
                    fixLit[s] = FixedLitLen(s);
                std::fill(fixDist, fixDist + 30, u8(5));
                Canonical(fixLit, 288, litCodes);
                Canonical(fixDist, 30, distCodes);
                useLit = fixLit;
                useDist = fixDist;
            } else {
                PutBits(2, 2, out);
                PutBits(hlit - 257, 5, out);
                PutBits(hdist - 1, 5, out);
                PutBits(hclen - 4, 4, out);
                for (u32 i = 0; i < hclen; ++i)
                    PutBits(clLens[ClOrder[i]], 3, out);
                u16 clCodes[19];
                Canonical(clLens, 19, clCodes);
                for (const ClSym& c : cl) {
                    PutBits(clCodes[c.sym], clLens[c.sym], out);
                    if (c.sym == 16)
                        PutBits(c.extra, 2, out);
                    else if (c.sym == 17)
                        PutBits(c.extra, 3, out);
                    else if (c.sym == 18)
                        PutBits(c.extra, 7, out);
                }
                Canonical(litLens, 286, litCodes);
                Canonical(distLens, 30, distCodes);
            }
            for (const Token& tk : tokens) {
                if (!tk.dist) {
                    PutBits(litCodes[tk.litLen], useLit[tk.litLen], out);
                    continue;
                }
                u32 lc = tb.lenCode[tk.litLen];
                PutBits(litCodes[257 + lc], useLit[257 + lc], out);
                if (LenExtra[lc])
                    PutBits(tk.litLen - LenBase[lc], LenExtra[lc], out);
                u32 dc = tb.DistCode(tk.dist);
                PutBits(distCodes[dc], useDist[dc], out);
                if (DistExtra[dc])
                    PutBits(tk.dist - DistBase[dc], DistExtra[dc], out);
            }
            PutBits(litCodes[256], useLit[256], out);
        }
    }
    usize keep = std::min<usize>(m_buf.size(), WindowSize);
    m_buf.erase(m_buf.begin(), m_buf.end() - keep);
    m_hist = u32(m_buf.size());
}

std::vector<u8> Deflate(std::span<const u8> in, int level) {
    DeflateEncoder enc(level);
    std::vector<u8> out;
    enc.Write(in, out);
    enc.Finish(out);
    return out;
}

} // namespace Rift
