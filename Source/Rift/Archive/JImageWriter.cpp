#include "Rift/Archive/JImageWriter.h"

#include <algorithm>
#include <string_view>
#include <unordered_map>

namespace Rift {

namespace {

u32 Hash(std::string_view s, u32 seed = 0x01000193) {
    for (unsigned char c : s)
        seed = (seed * 0x01000193) ^ c;
    return seed & 0x7fffffff;
}

void Put4(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(u8(v >> (8 * i)));
}

struct Location {
    std::string name;
    u32 module = 0, parent = 0, base = 0, extension = 0;
    u64 offset = 0, size = 0;
};

} // namespace

std::vector<u8> WriteJImage(u32 version, const std::vector<JImageEntry>& entries) {
    std::vector<char> strings(1, 0);
    std::unordered_map<std::string, u32> stringIndex{{"", 0}};
    auto str = [&](std::string_view s) {
        auto [it, fresh] = stringIndex.emplace(std::string(s), u32(strings.size()));
        if (fresh) {
            strings.insert(strings.end(), s.begin(), s.end());
            strings.push_back(0);
        }
        return it->second;
    };
    std::vector<Location> locations;
    std::vector<u8> resources;
    Location packages;
    packages.name = "/packages";
    packages.base = str("/packages");
    locations.push_back(packages);
    for (const JImageEntry& e : entries) {
        Location l;
        usize slash = e.path.rfind('/');
        std::string_view parent = slash == std::string::npos ? std::string_view() : std::string_view(e.path).substr(0, slash);
        std::string_view file = slash == std::string::npos ? std::string_view(e.path) : std::string_view(e.path).substr(slash + 1);
        usize dot = file.rfind('.');
        std::string_view base = dot == std::string_view::npos ? file : file.substr(0, dot);
        std::string_view ext = dot == std::string_view::npos ? std::string_view() : file.substr(dot + 1);
        l.name = "/" + e.module + "/" + e.path;
        l.module = str(e.module);
        l.parent = str(parent);
        l.base = str(base);
        l.extension = str(ext);
        l.offset = resources.size();
        l.size = e.bytes.size();
        resources.insert(resources.end(), e.bytes.begin(), e.bytes.end());
        locations.push_back(std::move(l));
    }
    // Attribute streams: a kind and length byte, then the value big-endian in as few bytes as it needs.
    std::vector<u8> attrs;
    std::vector<u32> attrOffset(locations.size());
    for (usize i = 0; i < locations.size(); ++i) {
        const Location& l = locations[i];
        attrOffset[i] = u32(attrs.size());
        auto put = [&](u8 kind, u64 v) {
            if (!v)
                return;
            u32 n = 1;
            while (n < 8 && (v >> (8 * n)))
                ++n;
            attrs.push_back(u8(kind << 3 | (n - 1)));
            for (u32 k = n; k-- > 0;)
                attrs.push_back(u8(v >> (8 * k)));
        };
        put(1, l.module);
        put(2, l.parent);
        put(3, l.base);
        put(4, l.extension);
        put(5, l.offset);
        put(7, l.size);
        attrs.push_back(0);
    }
    // Perfect hash: crowded buckets first, each with a seed that spreads its names over free slots; lone names
    // take the slots left, named by a negative redirect.
    u32 n = u32(locations.size());
    std::vector<std::vector<u32>> buckets(n);
    for (u32 i = 0; i < n; ++i)
        buckets[Hash(locations[i].name) % n].push_back(i);
    std::vector<u32> order(n);
    for (u32 i = 0; i < n; ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](u32 a, u32 b) { return buckets[a].size() > buckets[b].size(); });
    std::vector<i32> redirect(n, 0);
    std::vector<i32> slot(n, -1);
    for (u32 b : order) {
        const std::vector<u32>& names = buckets[b];
        if (names.size() <= 1)
            break;
        for (u32 seed = 1;; ++seed) {
            std::vector<u32> taken;
            bool ok = true;
            for (u32 name : names) {
                u32 s = Hash(locations[name].name, seed) % n;
                if (slot[s] >= 0 || std::find(taken.begin(), taken.end(), s) != taken.end()) {
                    ok = false;
                    break;
                }
                taken.push_back(s);
            }
            if (!ok)
                continue;
            for (usize k = 0; k < names.size(); ++k)
                slot[taken[k]] = i32(names[k]);
            redirect[b] = i32(seed);
            break;
        }
    }
    u32 free = 0;
    for (u32 b : order) {
        if (buckets[b].size() != 1)
            continue;
        while (slot[free] >= 0)
            ++free;
        slot[free] = i32(buckets[b][0]);
        redirect[b] = -1 - i32(free);
    }
    std::vector<u8> out;
    for (u32 v : {0xcafedadau, version, 0u, n, n, u32(attrs.size()), u32(strings.size())})
        Put4(out, v);
    for (i32 r : redirect)
        Put4(out, u32(r));
    for (i32 s : slot)
        Put4(out, attrOffset[usize(s)]);
    out.insert(out.end(), attrs.begin(), attrs.end());
    out.insert(out.end(), strings.begin(), strings.end());
    out.insert(out.end(), resources.begin(), resources.end());
    out.resize(out.size() + 8, 0);
    return out;
}

} // namespace Rift
