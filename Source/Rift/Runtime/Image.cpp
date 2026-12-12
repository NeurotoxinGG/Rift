#include "Rift/Runtime/Image.h"

#include <cstring>
#include <unordered_map>

namespace Rift::Runtime {

namespace {

constexpr char Magic[8] = {'R', 'I', 'F', 'T', 'I', 'M', 'G', '2'};

struct Writer {
    std::vector<u8> out;
    void Var(u64 v) {
        while (v >= 0x80) {
            out.push_back(u8(v | 0x80));
            v >>= 7;
        }
        out.push_back(u8(v));
    }
    void Bytes(std::span<const u8> b) {
        Var(b.size());
        out.insert(out.end(), b.begin(), b.end());
    }
    void Str(std::string_view s) { Bytes({reinterpret_cast<const u8*>(s.data()), s.size()}); }
};

struct Reader {
    std::span<const u8> in;
    usize pos = 0;
    bool ok = true;
    u64 Var() {
        u64 v = 0;
        for (u32 shift = 0; shift < 64; shift += 7) {
            if (pos >= in.size()) {
                ok = false;
                return 0;
            }
            u8 b = in[pos++];
            v |= u64(b & 0x7f) << shift;
            if (!(b & 0x80))
                return v;
        }
        ok = false;
        return 0;
    }
    std::span<const u8> Bytes() {
        u64 n = Var();
        if (!ok || in.size() - pos < n) {
            ok = false;
            return {};
        }
        auto b = in.subspan(pos, usize(n));
        pos += usize(n);
        return b;
    }
    std::string Str() {
        auto b = Bytes();
        return {b.begin(), b.end()};
    }
};

} // namespace

// Layout: magic, string table, check table (string, value), then per method its key, code, symbols and checks as
// table indices, relocations as offset deltas, and site bytecode indices. Integers are LEB128.
std::vector<u8> Image::Serialize() const {
    std::vector<std::string_view> strings;
    std::unordered_map<std::string_view, u32> stringIndex;
    auto str = [&](std::string_view s) {
        auto [it, fresh] = stringIndex.emplace(s, u32(strings.size()));
        if (fresh)
            strings.push_back(s);
        return it->second;
    };
    std::vector<std::pair<u32, u64>> checks;
    std::unordered_map<std::string, u32> checkIndex;
    auto check = [&](const std::pair<std::string, u64>& c) {
        std::string key = c.first + '\0' + std::to_string(c.second);
        auto [it, fresh] = checkIndex.emplace(key, u32(checks.size()));
        if (fresh)
            checks.push_back({str(c.first), c.second});
        return it->second;
    };
    Writer body;
    body.Var(methods.size());
    for (const ImageMethod& m : methods) {
        body.Var(str(m.key));
        body.Bytes(m.code);
        body.Var(m.symbols.size());
        for (const std::string& s : m.symbols)
            body.Var(str(s));
        body.Var(m.relocs.size());
        u32 last = 0;
        for (const R6::Reloc& r : m.relocs) {
            body.Var(r.offset - last);
            body.Var(r.sym);
            last = r.offset;
        }
        body.Var(m.siteBcis.size());
        for (u32 b : m.siteBcis)
            body.Var(b);
        body.Var(m.checks.size());
        for (auto& c : m.checks)
            body.Var(check(c));
    }
    Writer w;
    w.out.insert(w.out.end(), Magic, Magic + 8);
    w.Var(strings.size());
    for (std::string_view s : strings)
        w.Str(s);
    w.Var(checks.size());
    for (auto& [k, v] : checks) {
        w.Var(k);
        w.Var(v);
    }
    w.out.insert(w.out.end(), body.out.begin(), body.out.end());
    return std::move(w.out);
}

bool Image::Deserialize(std::span<const u8> bytes, std::string& error) {
    if (bytes.size() < 8 || std::memcmp(bytes.data(), Magic, 8) != 0) {
        error = "not a Rift image";
        return false;
    }
    Reader r{bytes, 8};
    std::vector<std::string> strings(usize(r.Var()));
    for (std::string& s : strings)
        s = r.Str();
    auto str = [&](u64 i) -> const std::string& {
        static const std::string empty;
        if (i >= strings.size()) {
            r.ok = false;
            return empty;
        }
        return strings[usize(i)];
    };
    std::vector<std::pair<std::string, u64>> checks(usize(r.Var()));
    for (auto& c : checks) {
        c.first = str(r.Var());
        c.second = r.Var();
    }
    u64 n = r.Var();
    methods.clear();
    for (u64 i = 0; i < n && r.ok; ++i) {
        ImageMethod& m = methods.emplace_back();
        m.key = str(r.Var());
        auto code = r.Bytes();
        m.code.assign(code.begin(), code.end());
        u64 ns = r.Var();
        for (u64 k = 0; k < ns && r.ok; ++k)
            m.symbols.push_back(str(r.Var()));
        u64 nr = r.Var();
        u32 last = 0;
        for (u64 k = 0; k < nr && r.ok; ++k) {
            last += u32(r.Var());
            m.relocs.push_back({last, u32(r.Var())});
        }
        u64 nb = r.Var();
        for (u64 k = 0; k < nb && r.ok; ++k)
            m.siteBcis.push_back(u32(r.Var()));
        u64 nc = r.Var();
        for (u64 k = 0; k < nc && r.ok; ++k) {
            u64 ci = r.Var();
            if (ci >= checks.size())
                r.ok = false;
            else
                m.checks.push_back(checks[usize(ci)]);
        }
        for (const R6::Reloc& rel : m.relocs)
            if (rel.sym >= m.symbols.size() || usize(rel.offset) + 8 > m.code.size())
                r.ok = false;
    }
    if (!r.ok)
        error = "truncated or corrupt image";
    return r.ok;
}

} // namespace Rift::Runtime
