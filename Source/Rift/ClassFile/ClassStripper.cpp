#include "Rift/ClassFile/ClassStripper.h"

#include <string_view>

namespace Rift {

namespace {

struct Reader {
    std::span<const u8> b;
    usize at = 0;
    bool ok = true;

    u8 U1() { return at < b.size() ? b[at++] : (ok = false, u8(0)); }
    u16 U2() { return u16(U1() << 8 | U1()); }
    u32 U4() { return u32(U2()) << 16 | U2(); }
    std::span<const u8> Bytes(usize n) {
        if (at + n > b.size()) {
            ok = false;
            return {};
        }
        std::span<const u8> s = b.subspan(at, n);
        at += n;
        return s;
    }
};

void Put2(std::vector<u8>& o, u16 v) {
    o.push_back(u8(v >> 8));
    o.push_back(u8(v));
}

void Put4(std::vector<u8>& o, u32 v) {
    Put2(o, u16(v >> 16));
    Put2(o, u16(v));
}

void Put(std::vector<u8>& o, std::span<const u8> s) { o.insert(o.end(), s.begin(), s.end()); }

} // namespace

bool StripClassFile(std::span<const u8> in, std::vector<u8>& out) {
    Reader r{in};
    if (r.U4() != 0xCAFEBABE)
        return false;
    r.Bytes(4);
    u16 count = r.U2();
    std::vector<std::string_view> utf8(count);
    for (u16 i = 1; i < count && r.ok; ++i) {
        switch (r.U1()) {
        case 1: {
            u16 len = r.U2();
            std::span<const u8> s = r.Bytes(len);
            utf8[i] = {reinterpret_cast<const char*>(s.data()), s.size()};
            break;
        }
        case 7: case 8: case 16: case 19: case 20:
            r.Bytes(2);
            break;
        case 15:
            r.Bytes(3);
            break;
        case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18:
            r.Bytes(4);
            break;
        case 5: case 6:
            r.Bytes(8);
            ++i;
            break;
        default:
            return false;
        }
    }
    auto name = [&](u16 i) { return i < count ? utf8[i] : std::string_view(); };
    out.assign(in.begin(), in.begin() + i64(r.at));
    Put(out, r.Bytes(6)); // access, this, super
    u16 interfaces = r.U2();
    Put2(out, interfaces);
    Put(out, r.Bytes(usize(interfaces) * 2));
    // Fields and class attributes are copied; methods lose what only their bytecode needs.
    auto copyAttributes = [&] {
        u16 n = r.U2();
        Put2(out, n);
        for (u16 a = 0; a < n && r.ok; ++a) {
            Put(out, r.Bytes(2));
            u32 len = r.U4();
            Put4(out, len);
            Put(out, r.Bytes(len));
        }
    };
    u16 fields = r.U2();
    Put2(out, fields);
    for (u16 f = 0; f < fields && r.ok; ++f) {
        Put(out, r.Bytes(6));
        copyAttributes();
    }
    u16 methods = r.U2();
    Put2(out, methods);
    for (u16 m = 0; m < methods && r.ok; ++m) {
        Put(out, r.Bytes(6));
        u16 n = r.U2();
        Put2(out, n);
        for (u16 a = 0; a < n && r.ok; ++a) {
            u16 nameIndex = r.U2();
            u32 len = r.U4();
            std::span<const u8> body = r.Bytes(len);
            Put2(out, nameIndex);
            if (name(nameIndex) != "Code") {
                Put4(out, len);
                Put(out, body);
                continue;
            }
            Reader c{body};
            std::span<const u8> limits = c.Bytes(4);
            c.Bytes(c.U4());
            c.Bytes(usize(c.U2()) * 8);
            std::vector<u8> code;
            Put(code, limits);
            Put4(code, 1);
            code.push_back(0xbf); // athrow
            Put2(code, 0);
            u16 subs = c.U2();
            std::vector<u8> kept;
            u16 keptCount = 0;
            for (u16 s = 0; s < subs && c.ok; ++s) {
                u16 subName = c.U2();
                u32 subLen = c.U4();
                std::span<const u8> sub = c.Bytes(subLen);
                if (name(subName) == "LineNumberTable") {
                    Put2(kept, subName);
                    Put4(kept, subLen);
                    Put(kept, sub);
                    ++keptCount;
                }
            }
            if (!c.ok)
                return false;
            Put2(code, keptCount);
            Put(code, kept);
            Put4(out, u32(code.size()));
            Put(out, code);
        }
    }
    copyAttributes();
    return r.ok && r.at == in.size();
}

} // namespace Rift
