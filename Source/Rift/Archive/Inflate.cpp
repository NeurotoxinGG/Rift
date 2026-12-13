#include "Rift/Archive/Inflate.h"

#include <algorithm>
#include <cstring>

namespace Rift {

namespace {

constexpr u32 LitPrimaryBits = 10;
constexpr u32 DistPrimaryBits = 8;
constexpr u32 SubtableFlag = 1u << 20;

constexpr u16 LengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr u8 LengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr u16 DistBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                              193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr u8 DistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
constexpr u8 CodeLengthOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

struct HuffmanTable {
    u32 entries[1024 + 286 * 32];
    u32 primaryBits;
    u32 used;

    bool Build(const u8* lengths, u32 count, u32 primary) {
        primaryBits = primary;
        u16 histogram[16] = {};
        for (u32 i = 0; i < count; ++i)
            histogram[lengths[i]]++;
        histogram[0] = 0;
        u32 maxLen = 0;
        i32 left = 1;
        for (u32 len = 1; len <= 15; ++len) {
            left = (left << 1) - histogram[len];
            if (left < 0)
                return false;
            if (histogram[len])
                maxLen = len;
        }
        u16 next[16];
        u32 code = 0;
        for (u32 len = 1; len <= 15; ++len) {
            code = (code + histogram[len - 1]) << 1;
            next[len] = u16(code);
        }
        u32 primarySize = 1u << primary;
        std::memset(entries, 0, primarySize * sizeof(u32));
        used = primarySize;
        u32 subBits = maxLen > primary ? maxLen - primary : 0;
        for (u32 sym = 0; sym < count; ++sym) {
            u32 len = lengths[sym];
            if (!len)
                continue;
            u32 c = next[len]++;
            u32 rev = 0;
            for (u32 i = 0; i < len; ++i)
                rev |= ((c >> i) & 1) << (len - 1 - i);
            u32 entry = sym | len << 16;
            if (len <= primary) {
                for (u32 i = rev; i < primarySize; i += 1u << len)
                    entries[i] = entry;
                continue;
            }
            u32 head = rev & (primarySize - 1);
            if (!(entries[head] & SubtableFlag)) {
                if (used + (1u << subBits) > std::size(entries))
                    return false;
                entries[head] = SubtableFlag | used | subBits << 16;
                std::memset(entries + used, 0, sizeof(u32) << subBits);
                used += 1u << subBits;
            }
            u32 base = entries[head] & 0xffff;
            u32 tail = rev >> primary;
            u32 tailLen = len - primary;
            for (u32 i = tail; i < (1u << subBits); i += 1u << tailLen)
                entries[base + i] = entry;
        }
        return true;
    }
};

class Decoder {
public:
    Decoder(std::span<const u8> in, u8* out, usize outSize, bool exact = true)
        : m_inBegin(in.data()), m_in(in.data()), m_inEnd(in.data() + in.size()), m_outBegin(out), m_out(out),
          m_outEnd(out + outSize), m_exact(exact) {}

    InflateResult Run();
    usize Produced() const { return usize(m_out - m_outBegin); }
    usize Consumed() const {
        u32 buffered = m_count >> 3;
        u32 phantom = m_overrun >> 3;
        usize read = usize(m_in - m_inBegin);
        usize unread = buffered > phantom ? buffered - phantom : 0;
        return read > unread ? read - unread : 0;
    }

private:
    RIFT_INLINE void Refill() {
        if (m_inEnd - m_in >= 8) [[likely]] {
            u64 w;
            std::memcpy(&w, m_in, 8);
            m_bits |= w << m_count;
            m_in += (63 - m_count) >> 3;
            m_count |= 56;
            return;
        }
        while (m_count <= 56) {
            if (m_in < m_inEnd)
                m_bits |= u64(*m_in++) << m_count;
            else
                m_overrun += 8;
            m_count += 8;
        }
    }

    RIFT_INLINE u32 Bits(u32 n) {
        u32 v = u32(m_bits & ((1ull << n) - 1));
        m_bits >>= n;
        m_count -= n;
        return v;
    }

    RIFT_INLINE u32 Decode(const HuffmanTable& t) {
        u32 e = t.entries[m_bits & ((1u << t.primaryBits) - 1)];
        if (e & SubtableFlag) [[unlikely]] {
            m_bits >>= t.primaryBits;
            m_count -= t.primaryBits;
            u32 sub = (e >> 16) & 0xf;
            e = t.entries[(e & 0xffff) + (m_bits & ((1u << sub) - 1))];
            u32 len = (e >> 16) - t.primaryBits;
            m_bits >>= len;
            m_count -= len;
            return e & 0xffff;
        }
        u32 len = e >> 16;
        m_bits >>= len;
        m_count -= len;
        return e & 0xffff;
    }

    bool ReadDynamicTables();
    void FixedTables();
    InflateResult Stored();
    InflateResult Codes();

    const u8* m_inBegin;
    const u8* m_in;
    const u8* m_inEnd;
    u8* m_outBegin;
    u8* m_out;
    u8* m_outEnd;
    bool m_exact;
    u64 m_bits = 0;
    u32 m_count = 0;
    u32 m_overrun = 0;
    HuffmanTable m_lit;
    HuffmanTable m_dist;
};

void Decoder::FixedTables() {
    u8 lengths[288 + 32];
    std::memset(lengths, 8, 144);
    std::memset(lengths + 144, 9, 112);
    std::memset(lengths + 256, 7, 24);
    std::memset(lengths + 280, 8, 8);
    std::memset(lengths + 288, 5, 32);
    m_lit.Build(lengths, 288, LitPrimaryBits);
    m_dist.Build(lengths + 288, 32, DistPrimaryBits);
}

bool Decoder::ReadDynamicTables() {
    Refill();
    u32 hlit = Bits(5) + 257;
    u32 hdist = Bits(5) + 1;
    u32 hclen = Bits(4) + 4;
    if (hlit > 286 || hdist > 30)
        return false;
    u8 clLengths[19] = {};
    Refill();
    for (u32 i = 0; i < hclen; ++i) {
        if (i == 14)
            Refill();
        clLengths[CodeLengthOrder[i]] = u8(Bits(3));
    }
    HuffmanTable& cl = m_dist;
    if (!cl.Build(clLengths, 19, 7))
        return false;
    u8 lengths[286 + 30];
    u32 n = 0;
    while (n < hlit + hdist) {
        Refill();
        u32 sym = Decode(cl);
        if (sym < 16) {
            lengths[n++] = u8(sym);
            continue;
        }
        u32 repeat;
        u8 value = 0;
        if (sym == 16) {
            if (!n)
                return false;
            value = lengths[n - 1];
            repeat = 3 + Bits(2);
        } else if (sym == 17) {
            repeat = 3 + Bits(3);
        } else {
            repeat = 11 + Bits(7);
        }
        if (n + repeat > hlit + hdist)
            return false;
        std::memset(lengths + n, value, repeat);
        n += repeat;
    }
    if (!lengths[256])
        return false;
    return m_lit.Build(lengths, hlit, LitPrimaryBits) && m_dist.Build(lengths + hlit, hdist, DistPrimaryBits);
}

InflateResult Decoder::Stored() {
    u32 drop = m_count & 7;
    m_bits >>= drop;
    m_count -= drop;
    u32 back = m_count >> 3;
    u32 phantom = m_overrun >> 3;
    m_in -= back > phantom ? back - phantom : 0;
    m_overrun = 0;
    m_bits = 0;
    m_count = 0;
    if (m_inEnd - m_in < 4)
        return InflateResult::Truncated;
    u16 len = u16(m_in[0] | m_in[1] << 8);
    u16 nlen = u16(m_in[2] | m_in[3] << 8);
    m_in += 4;
    if (u16(~nlen) != len)
        return InflateResult::BadData;
    if (m_inEnd - m_in < len)
        return InflateResult::Truncated;
    if (m_outEnd - m_out < len)
        return InflateResult::SizeMismatch;
    std::memcpy(m_out, m_in, len);
    m_out += len;
    m_in += len;
    return InflateResult::Ok;
}

InflateResult Decoder::Codes() {
    for (;;) {
        Refill();
        if (m_overrun > m_count) [[unlikely]]
            return InflateResult::Truncated;
        u32 sym = Decode(m_lit);
        if (sym < 256) {
            if (m_out == m_outEnd) [[unlikely]]
                return InflateResult::SizeMismatch;
            *m_out++ = u8(sym);
            continue;
        }
        if (sym == 256)
            return InflateResult::Ok;
        sym -= 257;
        if (sym >= 29)
            return InflateResult::BadData;
        u32 length = LengthBase[sym] + Bits(LengthExtra[sym]);
        u32 dsym = Decode(m_dist);
        if (dsym >= 30)
            return InflateResult::BadData;
        Refill();
        u32 dist = DistBase[dsym] + Bits(DistExtra[dsym]);
        if (dist > usize(m_out - m_outBegin)) [[unlikely]]
            return InflateResult::BadData;
        if (usize(m_outEnd - m_out) < length) [[unlikely]]
            return InflateResult::SizeMismatch;
        const u8* src = m_out - dist;
        if (dist >= 8 && usize(m_outEnd - m_out) >= length + 8) {
            u8* dst = m_out;
            u8* end = m_out + length;
            do {
                std::memcpy(dst, src, 8);
                dst += 8;
                src += 8;
            } while (dst < end);
        } else {
            for (u32 i = 0; i < length; ++i)
                m_out[i] = src[i];
        }
        m_out += length;
    }
}

InflateResult Decoder::Run() {
    for (;;) {
        Refill();
        u32 final = Bits(1);
        u32 type = Bits(2);
        InflateResult r;
        switch (type) {
        case 0:
            r = Stored();
            break;
        case 1:
            FixedTables();
            r = Codes();
            break;
        case 2:
            r = ReadDynamicTables() ? Codes() : InflateResult::BadData;
            break;
        default:
            return InflateResult::BadData;
        }
        if (r != InflateResult::Ok)
            return r;
        if (m_overrun > m_count + 64)
            return InflateResult::Truncated;
        if (final)
            return !m_exact || m_out == m_outEnd ? InflateResult::Ok : InflateResult::SizeMismatch;
    }
}

} // namespace

struct InflateStream::Tables {
    HuffmanTable lit;
    HuffmanTable dist;
};

InflateStream::InflateStream(bool zlib) : zlibMode(zlib), m_state(zlib ? ZHeader : BlockHeader), m_tables(nullptr) {}

InflateStream::~InflateStream() { delete m_tables; }

// The running Adler-32 of a zlib stream's output, over what was decoded since the last check.
void InflateStream::Check() {
    if (!zlibMode || m_checked >= m_len)
        return;
    u32 a = m_sum & 0xffff, b = m_sum >> 16;
    const u8* p = m_win.data() + m_checked;
    usize n = m_len - m_checked;
    while (n) {
        usize chunk = std::min<usize>(n, 5552);
        n -= chunk;
        while (chunk--) {
            a += *p++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    m_sum = b << 16 | a;
    m_checked = m_len;
}

bool InflateStream::SetDictionary(std::span<const u8> dict) {
    if (zlibMode) {
        u32 a = 1, b = 0;
        for (u8 c : dict) {
            a = (a + c) % 65521;
            b = (b + a) % 65521;
        }
        if (m_state != DictWait || (b << 16 | a) != m_dictId)
            return false;
        m_state = BlockHeader;
    } else if (m_len != m_taken || m_state == Done || m_state == Bad) {
        return false;
    }
    // The dictionary is history the stream may copy from, never output.
    Reserve(dict.size());
    if (!dict.empty())
        std::memcpy(m_win.data() + m_len, dict.data(), dict.size());
    m_len += dict.size();
    m_taken = m_checked = m_len;
    return true;
}

bool InflateStream::Pull() {
    if (!m_avail)
        return false;
    m_hold |= u64(*m_next++) << m_bits;
    m_bits += 8;
    --m_avail;
    return true;
}

bool InflateStream::Need(u32 n) {
    while (m_bits < n)
        if (!Pull())
            return false;
    return true;
}

u32 InflateStream::Bits(u32 n) {
    u32 v = u32(m_hold & ((u64(1) << n) - 1));
    m_hold >>= n;
    m_bits -= n;
    return v;
}

bool InflateStream::DecodeSym(const void* table, u32& sym) {
    const auto& t = *static_cast<const HuffmanTable*>(table);
    for (;;) {
        u32 e = t.entries[m_hold & ((1u << t.primaryBits) - 1)];
        if (e & SubtableFlag) {
            u32 sub = (e >> 16) & 0xf;
            e = t.entries[(e & 0xffff) + ((m_hold >> t.primaryBits) & ((1u << sub) - 1))];
        }
        u32 len = e >> 16;
        if (len && len <= m_bits) {
            Bits(len);
            sym = e & 0xffff;
            return true;
        }
        if (!len && m_bits >= 15) {
            m_state = Bad;
            return false;
        }
        if (!Pull())
            return false;
    }
}

void InflateStream::Reserve(usize n) {
    if (m_len + n <= m_win.size())
        return;
    usize keep = std::min<usize>(m_taken, m_len > 32768 ? m_len - 32768 : 0);
    if (keep >= (64u << 10)) {
        Check();
        std::memmove(m_win.data(), m_win.data() + keep, m_len - keep);
        m_len -= keep;
        m_taken -= keep;
        m_checked -= keep;
        if (m_len + n <= m_win.size())
            return;
    }
    m_win.resize(std::max<usize>({m_win.size() * 2, m_len + n, 128u << 10}));
}

bool InflateStream::Copy(u32 dist, u32 len) {
    if (dist > m_len) {
        m_state = Bad;
        return false;
    }
    Reserve(len + 8);
    u8* dst = m_win.data() + m_len;
    const u8* src = dst - dist;
    if (dist >= 8) {
        for (u32 i = 0; i < len; i += 8)
            std::memcpy(dst + i, src + i, 8);
    } else {
        for (u32 i = 0; i < len; ++i)
            dst[i] = src[i];
    }
    m_len += len;
    return true;
}

// Decodes whole symbols while 16 input bytes remain, then hands the whole bytes it did not use back to the input.
void InflateStream::FastCodes() {
    const HuffmanTable& lit = m_tables->lit;
    const HuffmanTable& dist = m_tables->dist;
    auto refill = [&] {
        u64 w;
        std::memcpy(&w, m_next, 8);
        m_hold |= w << m_bits;
        u32 n = (63 - m_bits) >> 3;
        m_next += n;
        m_avail -= n;
        m_bits += n * 8;
    };
    auto decode = [&](const HuffmanTable& t) {
        u32 e = t.entries[m_hold & ((1u << t.primaryBits) - 1)];
        if (e & SubtableFlag) [[unlikely]] {
            u32 sub = (e >> 16) & 0xf;
            e = t.entries[(e & 0xffff) + ((m_hold >> t.primaryBits) & ((1u << sub) - 1))];
        }
        u32 len = e >> 16;
        m_hold >>= len;
        m_bits -= len;
        return len ? e & 0xffff : 0xffffu;
    };
    while (m_avail >= 16 && !OutputFull()) {
        refill();
        u32 sym = decode(lit);
        if (sym < 256) {
            Reserve(1);
            m_win[m_len++] = u8(sym);
            continue;
        }
        if (sym == 256) {
            m_state = m_final ? (zlibMode ? Trailer : Done) : BlockHeader;
            break;
        }
        sym -= 257;
        if (sym >= 29) {
            m_state = Bad;
            break;
        }
        u32 length = LengthBase[sym] + Bits(LengthExtra[sym]);
        u32 dsym = decode(dist);
        if (dsym >= 30) {
            m_state = Bad;
            break;
        }
        refill();
        if (!Copy(DistBase[dsym] + Bits(DistExtra[dsym]), length))
            break;
    }
    u32 back = m_bits >> 3;
    m_next -= back;
    m_avail += back;
    m_bits &= 7;
    m_hold &= (u64(1) << m_bits) - 1;
}

usize InflateStream::Feed(std::span<const u8> in, Status& status) {
    m_next = in.data();
    m_avail = in.size();
    if (!m_tables)
        m_tables = new Tables;
    HuffmanTable& lit = m_tables->lit;
    HuffmanTable& dist = m_tables->dist;
    bool going = true;
    while (going && !OutputFull()) {
        switch (m_state) {
        case ZHeader: {
            if (!Need(16)) {
                going = false;
                break;
            }
            u32 h = Bits(8) << 8;
            h |= Bits(8);
            if ((h >> 8 & 0x0f) != 8 || h % 31) {
                m_state = Bad;
                break;
            }
            m_state = h & 0x20 ? DictId : BlockHeader;
            break;
        }
        case DictId:
            if (!Need(32)) {
                going = false;
                break;
            }
            m_dictId = 0;
            for (int i = 0; i < 4; ++i)
                m_dictId = m_dictId << 8 | Bits(8);
            m_state = DictWait;
            [[fallthrough]];
        case DictWait:
            status = Status::NeedDictionary;
            return in.size() - m_avail;
        case BlockHeader: {
            if (!Need(3)) {
                going = false;
                break;
            }
            m_final = Bits(1);
            u32 type = Bits(2);
            if (type == 0) {
                Bits(m_bits & 7);
                m_state = StoredLen;
            } else if (type == 1) {
                u8 lengths[288 + 32];
                std::memset(lengths, 8, 144);
                std::memset(lengths + 144, 9, 112);
                std::memset(lengths + 256, 7, 24);
                std::memset(lengths + 280, 8, 8);
                std::memset(lengths + 288, 5, 32);
                lit.Build(lengths, 288, LitPrimaryBits);
                dist.Build(lengths + 288, 32, DistPrimaryBits);
                m_state = Lit;
            } else if (type == 2) {
                m_state = TableCounts;
            } else {
                m_state = Bad;
            }
            break;
        }
        case StoredLen: {
            if (!Need(32)) {
                going = false;
                break;
            }
            u32 len = Bits(16);
            u32 nlen = Bits(16);
            if (len != (~nlen & 0xffff)) {
                m_state = Bad;
                break;
            }
            m_stored = len;
            m_state = m_stored ? StoredCopy : (m_final ? (zlibMode ? Trailer : Done) : BlockHeader);
            break;
        }
        case StoredCopy: {
            usize n = std::min<usize>(m_stored, m_avail);
            if (!n) {
                going = false;
                break;
            }
            n = std::min<usize>(n, 64u << 10);
            Reserve(n);
            std::memcpy(m_win.data() + m_len, m_next, n);
            m_len += n;
            m_next += n;
            m_avail -= n;
            m_stored -= u32(n);
            if (!m_stored)
                m_state = m_final ? (zlibMode ? Trailer : Done) : BlockHeader;
            break;
        }
        case TableCounts: {
            if (!Need(14)) {
                going = false;
                break;
            }
            m_hlit = Bits(5) + 257;
            m_hdist = Bits(5) + 1;
            m_hclen = Bits(4) + 4;
            if (m_hlit > 286 || m_hdist > 30) {
                m_state = Bad;
                break;
            }
            std::memset(m_lens, 0, 19);
            m_index = 0;
            m_state = TableCl;
            break;
        }
        case TableCl: {
            while (m_index < m_hclen && Need(3))
                m_lens[CodeLengthOrder[m_index++]] = u8(Bits(3));
            if (m_index < m_hclen) {
                going = false;
                break;
            }
            if (!dist.Build(m_lens, 19, 7)) {
                m_state = Bad;
                break;
            }
            m_index = 0;
            m_state = TableLens;
            break;
        }
        case TableLens: {
            u32 total = m_hlit + m_hdist;
            while (m_index < total) {
                // m_extra holds a repeat code whose extra bits have not arrived yet.
                u32 sym = m_extra;
                if (!sym) {
                    if (!DecodeSym(&dist, sym))
                        break;
                    if (sym < 16) {
                        m_lens[m_index++] = u8(sym);
                        continue;
                    }
                }
                u32 extra = sym == 16 ? 2 : sym == 17 ? 3 : 7;
                if (!Need(extra)) {
                    m_extra = sym;
                    break;
                }
                m_extra = 0;
                u32 repeat = (sym == 18 ? 11 : 3) + Bits(extra);
                if ((sym == 16 && !m_index) || m_index + repeat > total) {
                    m_state = Bad;
                    break;
                }
                std::memset(m_lens + m_index, sym == 16 ? m_lens[m_index - 1] : 0, repeat);
                m_index += repeat;
            }
            if (m_state == Bad)
                break;
            if (m_index < total) {
                going = false;
                break;
            }
            if (!m_lens[256] || !lit.Build(m_lens, m_hlit, LitPrimaryBits) ||
                !dist.Build(m_lens + m_hlit, m_hdist, DistPrimaryBits)) {
                m_state = Bad;
                break;
            }
            m_state = Lit;
            break;
        }
        case Lit: {
            FastCodes();
            if (m_state != Lit || OutputFull())
                break;
            u32 sym;
            if (!DecodeSym(&lit, sym)) {
                going = m_state == Bad;
                break;
            }
            if (sym < 256) {
                Reserve(1);
                m_win[m_len++] = u8(sym);
            } else if (sym == 256) {
                m_state = m_final ? (zlibMode ? Trailer : Done) : BlockHeader;
            } else if (sym - 257 >= 29) {
                m_state = Bad;
            } else {
                m_sym = sym - 257;
                m_state = LenBits;
            }
            break;
        }
        case LenBits:
            if (!Need(LengthExtra[m_sym])) {
                going = false;
                break;
            }
            m_length = LengthBase[m_sym] + Bits(LengthExtra[m_sym]);
            m_state = Dist;
            break;
        case Dist: {
            u32 sym;
            if (!DecodeSym(&dist, sym)) {
                going = m_state == Bad;
                break;
            }
            if (sym >= 30) {
                m_state = Bad;
                break;
            }
            m_sym = sym;
            m_state = DistBits;
            break;
        }
        case DistBits:
            if (!Need(DistExtra[m_sym])) {
                going = false;
                break;
            }
            if (Copy(DistBase[m_sym] + Bits(DistExtra[m_sym]), m_length))
                m_state = Lit;
            break;
        case Trailer:
            Bits(m_bits & 7);
            if (!Need(32)) {
                going = false;
                break;
            }
            m_adler = 0;
            for (int i = 0; i < 4; ++i)
                m_adler = m_adler << 8 | Bits(8);
            Check();
            m_state = m_adler == m_sum ? Done : Bad;
            break;
        case Done:
        case Bad:
            going = false;
            break;
        }
    }
    Check();
    // Whole bytes still held belong to the caller's input: hand them back.
    if (m_state == Done) {
        u32 back = m_bits >> 3;
        m_next -= back;
        m_avail += back;
        m_bits = 0;
        m_hold = 0;
    }
    status = m_state == Bad ? Status::Error : m_state == Done ? Status::Done : Status::Progress;
    return in.size() - m_avail;
}

// A finished stream gives its window and tables back: Inflaters are often dropped without end().
void InflateStream::Take(usize n) {
    m_taken += n;
    if (Finished()) {
        std::vector<u8>().swap(m_win);
        m_len = m_taken = m_checked = 0;
        delete m_tables;
        m_tables = nullptr;
    }
}

InflateResult Inflate(std::span<const u8> in, u8* out, usize outSize) {
    Decoder d(in, out, outSize);
    return d.Run();
}

InflateResult Inflate(std::span<const u8> in, std::vector<u8>& out) {
    usize consumed;
    return Inflate(in, out, consumed);
}

InflateResult Inflate(std::span<const u8> in, std::vector<u8>& out, usize& consumed) {
    usize cap = std::max<usize>(in.size() * 4, 4096);
    for (;;) {
        out.resize(cap);
        Decoder d(in, out.data(), cap, false);
        InflateResult r = d.Run();
        if (r == InflateResult::SizeMismatch && cap < (usize(1) << 31)) {
            cap *= 2;
            continue;
        }
        if (r == InflateResult::Ok) {
            out.resize(d.Produced());
            consumed = d.Consumed();
        }
        return r;
    }
}

} // namespace Rift
