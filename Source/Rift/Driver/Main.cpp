#include "Rift/Archive/ZipArchive.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/ClassFile/Opcodes.h"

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

static int ParseAll(const char* path) {
    auto start = std::chrono::steady_clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    std::string err;
    if (!cp.AddJar(path, err)) {
        std::fprintf(stderr, "rift: %s\n", err.c_str());
        return 1;
    }
    u32 classes = 0, methods = 0, failed = 0, badCode = 0;
    u64 codeBytes = 0;
    cp.ForEachClassName([&](std::string_view name) {
        const ClassFile* cf = cp.Load(name);
        if (!cf) {
            std::fprintf(stderr, "%s\n", cp.LastError().c_str());
            ++failed;
            return;
        }
        ++classes;
        for (const MethodInfo& m : cf->methods) {
            ++methods;
            if (!m.code)
                continue;
            const u8* code = m.code->bytecode.data();
            u32 len = u32(m.code->bytecode.size());
            codeBytes += len;
            for (u32 pc = 0; pc < len;) {
                u32 n = InstructionLength(code, pc, len);
                if (!n) {
                    ++badCode;
                    break;
                }
                pc += n;
            }
        }
    });
    auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("%u classes, %u methods, %llu code bytes, %u failed, %u bad code, %u symbols, %zu KiB arena, %.1f ms\n",
                classes, methods, (unsigned long long)codeBytes, failed, badCode, symbols.Size(), cp.ArenaBytes() / 1024, ms);
    return failed || badCode;
}

int main(int argc, char** argv) {
    if (argc >= 3 && !std::strcmp(argv[1], "jar-check"))
        return JarCheck(argv[2]);
    if (argc >= 3 && !std::strcmp(argv[1], "parse-all"))
        return ParseAll(argv[2]);
    std::fprintf(stderr, "usage: rift <command> ...\n  jar-check <jar>\n  parse-all <jar>\n");
    return 2;
}
