#pragma once

#include "Rift/Support/Types.h"

#include <cstring>
#include <span>

namespace Rift {

class ByteReader {
public:
    ByteReader() = default;
    ByteReader(const u8* data, usize size) : m_begin(data), m_cur(data), m_end(data + size) {}
    explicit ByteReader(std::span<const u8> s) : ByteReader(s.data(), s.size()) {}

    bool Ok() const { return !m_failed; }
    usize Offset() const { return usize(m_cur - m_begin); }
    usize Remaining() const { return usize(m_end - m_cur); }
    const u8* Cursor() const { return m_cur; }

    bool Need(usize n) {
        if (usize(m_end - m_cur) < n) [[unlikely]] {
            m_failed = true;
            m_cur = m_end;
            return false;
        }
        return true;
    }

    u8 U1() { return Need(1) ? *m_cur++ : 0; }
    u16 U2() {
        if (!Need(2))
            return 0;
        u16 v = u16(m_cur[0] << 8 | m_cur[1]);
        m_cur += 2;
        return v;
    }
    u32 U4() {
        if (!Need(4))
            return 0;
        u32 v = u32(m_cur[0]) << 24 | u32(m_cur[1]) << 16 | u32(m_cur[2]) << 8 | m_cur[3];
        m_cur += 4;
        return v;
    }
    u16 Le2() {
        if (!Need(2))
            return 0;
        u16 v = u16(m_cur[0] | m_cur[1] << 8);
        m_cur += 2;
        return v;
    }
    u32 Le4() {
        if (!Need(4))
            return 0;
        u32 v;
        std::memcpy(&v, m_cur, 4);
        m_cur += 4;
        return v;
    }
    std::span<const u8> Bytes(usize n) {
        if (!Need(n))
            return {};
        std::span<const u8> s{m_cur, n};
        m_cur += n;
        return s;
    }
    void Skip(usize n) {
        if (Need(n))
            m_cur += n;
    }
    void Seek(usize offset) {
        if (offset > usize(m_end - m_begin)) {
            m_failed = true;
            m_cur = m_end;
        } else {
            m_cur = m_begin + offset;
        }
    }

private:
    const u8* m_begin = nullptr;
    const u8* m_cur = nullptr;
    const u8* m_end = nullptr;
    bool m_failed = false;
};

} // namespace Rift
