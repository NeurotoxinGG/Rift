#include "Rift/Archive/ZipArchive.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/ClassFile/Opcodes.h"
#include "Rift/Universe/Universe.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

using namespace Rift;

namespace {

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

bool AddEntry(ClassPath& cp, const std::string& path) {
    std::string err;
    bool ok;
    if (path.ends_with("modules"))
        ok = cp.AddJImage(path, err);
    else if (path.ends_with(".jar") || path.ends_with(".zip"))
        ok = cp.AddJar(path, err);
    else
        ok = cp.AddDirectory(path);
    if (!ok)
        std::fprintf(stderr, "rift: %s\n", err.c_str());
    return ok;
}

int JarCheck(const char* path) {
    auto start = Clock::now();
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
    std::printf("%zu entries, %llu bytes, %u bad, %.1f ms\n", zip.Entries().size(), (unsigned long long)bytes, bad,
                MsSince(start));
    return bad ? 1 : 0;
}

int ParseAll(int argc, char** argv) {
    auto start = Clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    for (int i = 0; i < argc; ++i)
        if (!AddEntry(cp, argv[i]))
            return 1;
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
                    std::fprintf(stderr, "bad code: %.*s.%s at pc %u op 0x%02x\n", int(name.size()), name.data(),
                                 symbols.Str(m.name).data(), pc, code[pc]);
                    ++badCode;
                    break;
                }
                pc += n;
            }
        }
    });
    std::printf("%u classes, %u methods, %llu code bytes, %u failed, %u bad code, %u symbols, %zu KiB arena, %.1f ms\n",
                classes, methods, (unsigned long long)codeBytes, failed, badCode, symbols.Size(),
                cp.ArenaBytes() / 1024, MsSince(start));
    return failed || badCode;
}

int LinkAll(int argc, char** argv) {
    auto start = Clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    for (int i = 0; i < argc; ++i)
        if (!AddEntry(cp, argv[i]))
            return 1;
    Universe universe(cp, symbols);
    std::vector<std::string> names;
    cp.ForEachClassName([&](std::string_view n) { names.emplace_back(n); });
    u32 linked = 0;
    for (const std::string& n : names)
        linked += universe.Lookup(n) != nullptr;
    for (usize i = 0; i < universe.Errors().size() && i < 20; ++i)
        std::fprintf(stderr, "%s\n", universe.Errors()[i].c_str());
    std::printf("%u/%zu linked, %zu classes, %u fields, %u methods, %zu errors, %.1f ms\n", linked, names.size(),
                universe.Classes().size(), universe.FieldCount(), universe.MethodCount(), universe.Errors().size(),
                MsSince(start));
    return universe.Errors().empty() ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && !std::strcmp(argv[1], "jar-check"))
        return JarCheck(argv[2]);
    if (argc >= 3 && !std::strcmp(argv[1], "parse-all"))
        return ParseAll(argc - 2, argv + 2);
    if (argc >= 3 && !std::strcmp(argv[1], "link-all"))
        return LinkAll(argc - 2, argv + 2);
    std::fprintf(stderr, "usage: rift <command> ...\n"
                         "  jar-check <jar>\n"
                         "  parse-all <classpath entries...>\n"
                         "  link-all <classpath entries...>\n");
    return 2;
}
