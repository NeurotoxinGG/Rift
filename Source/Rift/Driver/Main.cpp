#include "Rift/Archive/ZipArchive.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

using namespace Rift;

static int JarCheck(const char* path) {
    auto start = std::chrono::steady_clock::now();
    ZipArchive zip;
    if (!zip.Open(path)) {
        std::fprintf(stderr, "rift: %s\n", zip.Error().c_str());
        return 1;
    }
    std::vector<u8> buf;
    u64 bytes = 0;
    u32 bad = 0;
    for (const ZipEntry& e : zip.Entries()) {
        if (!zip.Extract(e, buf)) {
            std::fprintf(stderr, "bad entry: %.*s\n", int(e.name.size()), e.name.data());
            ++bad;
        }
        bytes += buf.size();
    }
    auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("%zu entries, %llu bytes, %u bad, %.1f ms\n", zip.Entries().size(), (unsigned long long)bytes, bad, ms);
    return bad ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && !std::strcmp(argv[1], "jar-check"))
        return JarCheck(argv[2]);
    std::fprintf(stderr, "usage: rift <command> ...\n  jar-check <jar>\n");
    return 2;
}
