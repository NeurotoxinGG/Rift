#include <cstdio>
#include <algorithm>
#include <map>
#include <cstdlib>
#include "Rift/Runtime/Image.h"

#include <cstring>
#include <unordered_map>

namespace Rift::Runtime {

namespace {

constexpr char Magic[8] = {'R', 'I', 'F', 'T', 'I', 'M', 'G', '5'};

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

// Layout: magic, string table, check table (string, value), method index (key, offset of its body), then per method
// its code, symbols and checks as table indices, relocations as offset deltas, and site bytecode indices. Integers
// are LEB128.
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
    Writer body, index;
    index.Var(methods.size());
    for (const ImageMethod& m : methods) {
        index.Var(str(m.key));
        index.Var(body.out.size());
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
        body.Var(m.callSites.size());
        u32 lastCall = 0;
        for (auto [ret, site] : m.callSites) {
            body.Var(ret - lastCall);
            body.Var(site);
            lastCall = ret;
        }
        body.Var(m.checks.size());
        for (auto& c : m.checks)
            body.Var(check(c));
        body.Var(m.inlined.size());
        for (const ImageMethod::Inlined& f : m.inlined) {
            body.Var(str(f.method));
            body.Var(f.bci);
            body.Var(f.parent);
        }
        body.Var(m.inlinedSites.size());
        for (auto [site, frame] : m.inlinedSites) {
            body.Var(site);
            body.Var(frame);
        }
    }
    if (std::getenv("RIFT_IMAGE_STATS")) {
        usize code = 0, syms = 0, relocs = 0, sites = 0, chk = 0, strBytes = 0;
        for (const ImageMethod& m : methods) {
            code += m.code.size();
            syms += m.symbols.size();
            relocs += m.relocs.size();
            sites += m.siteBcis.size();
            chk += m.checks.size();
        }
        for (std::string_view s : strings)
            strBytes += s.size();
        std::map<std::string, usize> kinds;
        for (const ImageMethod& m : methods)
            for (const R6::Reloc& r : m.relocs) {
                std::string_view sym = m.symbols[r.sym];
                std::string k(sym.substr(0, sym.find(':')));
                if (k == "fn" || k == "vm")
                    k = std::string(sym);
                ++kinds[k];
            }
        std::vector<std::pair<usize, std::string>> top;
        for (auto& [k, n] : kinds)
            top.push_back({n, k});
        std::sort(top.rbegin(), top.rend());
        for (usize i = 0; i < top.size() && i < 25; ++i)
            std::fprintf(stderr, "  reloc %-28s %zu\n", top[i].second.c_str(), top[i].first);
        std::fprintf(stderr, "image: %zu methods, code %.1f MiB, body %.1f MiB, strings %zu (%.1f MiB), symbols %zu, "
                             "relocs %zu, sites %zu, checks %zu\n",
                     methods.size(), code / 1048576.0, body.out.size() / 1048576.0, strings.size(),
                     strBytes / 1048576.0, syms, relocs, sites, chk);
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
    w.out.insert(w.out.end(), index.out.begin(), index.out.end());
    w.out.insert(w.out.end(), body.out.begin(), body.out.end());
    return std::move(w.out);
}

bool Image::Deserialize(std::span<const u8> bytes, std::string& error) {
    if (bytes.size() < 8 || std::memcmp(bytes.data(), Magic, 8) != 0) {
        error = "not a Rift image";
        return false;
    }
    m_bytes = bytes;
    Reader r{bytes, 8};
    m_strings.resize(usize(r.Var()));
    for (std::string_view& s : m_strings) {
        auto b = r.Bytes();
        s = {reinterpret_cast<const char*>(b.data()), b.size()};
    }
    m_checks.resize(usize(r.Var()));
    for (auto& c : m_checks) {
        c.first = u32(r.Var());
        c.second = r.Var();
        if (c.first >= m_strings.size())
            r.ok = false;
    }
    u64 n = r.Var();
    m_index.clear();
    m_index.reserve(usize(n));
    for (u64 i = 0; i < n && r.ok; ++i) {
        u64 key = r.Var(), offset = r.Var();
        if (key >= m_strings.size())
            r.ok = false;
        m_index.push_back({u32(key), usize(offset)});
    }
    for (auto& e : m_index) {
        e.second += r.pos;
        if (e.second >= bytes.size())
            r.ok = false;
    }
    if (!r.ok)
        error = "truncated or corrupt image";
    return r.ok;
}

bool Image::LoadMethod(u32 i, ImageMethod& m) const {
    Reader r{m_bytes, m_index[i].second};
    auto str = [&](u64 k) -> std::string {
        if (k >= m_strings.size()) {
            r.ok = false;
            return {};
        }
        return std::string(m_strings[usize(k)]);
    };
    m.key = str(m_index[i].first);
    m.view = r.Bytes();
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
    u64 ncs = r.Var();
    u32 lastCall = 0;
    for (u64 k = 0; k < ncs && r.ok; ++k) {
        lastCall += u32(r.Var());
        m.callSites.push_back({lastCall, u32(r.Var())});
    }
    u64 nc = r.Var();
    for (u64 k = 0; k < nc && r.ok; ++k) {
        u64 ci = r.Var();
        if (ci >= m_checks.size())
            r.ok = false;
        else
            m.checks.push_back({str(m_checks[usize(ci)].first), m_checks[usize(ci)].second});
    }
    u64 ni = r.Var();
    for (u64 k = 0; k < ni && r.ok; ++k) {
        std::string method = str(r.Var());
        u32 bci = u32(r.Var());
        m.inlined.push_back({std::move(method), bci, u32(r.Var())});
    }
    u64 nis = r.Var();
    for (u64 k = 0; k < nis && r.ok; ++k) {
        u32 site = u32(r.Var());
        m.inlinedSites.push_back({site, u32(r.Var())});
    }
    for (const R6::Reloc& rel : m.relocs)
        if (rel.sym >= m.symbols.size() || usize(rel.offset) + 8 > m.view.size())
            r.ok = false;
    return r.ok;
}

} // namespace Rift::Runtime
