#include "Rift/Archive/ZipArchive.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/ClassFile/Opcodes.h"
#include "Rift/HIR/GraphBuilder.h"
#include "Rift/HIR/Printer.h"
#include "Rift/HIR/Verifier.h"
#include "Rift/Universe/Universe.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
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

// rift hir <entries...> -- <class> [method]
int DumpHir(int argc, char** argv, bool all) {
    int sep = 0;
    while (sep < argc && std::strcmp(argv[sep], "--"))
        ++sep;
    SymbolTable symbols;
    ClassPath cp(symbols);
    for (int i = 0; i < sep; ++i)
        if (!AddEntry(cp, argv[i]))
            return 1;
    Universe universe(cp, symbols);
    std::vector<std::string> classes;
    if (all) {
        std::vector<std::string> jars(argv + sep + 1, argv + argc);
        ZipArchive zip;
        for (const std::string& j : jars) {
            if (j.ends_with("modules")) {
                JImage image;
                if (!image.Open(j))
                    return 1;
                image.ForEach([&](std::string_view n) {
                    if (n.ends_with(".class") && n != "module-info.class")
                        classes.emplace_back(n.substr(0, n.size() - 6));
                });
                continue;
            }
            if (!zip.Open(j))
                return 1;
            for (const ZipEntry& e : zip.Entries())
                if (e.name.ends_with(".class") && e.name.find("META-INF/") == std::string_view::npos)
                    classes.emplace_back(e.name.substr(0, e.name.size() - 6));
        }
    } else if (sep + 1 < argc) {
        classes.emplace_back(argv[sep + 1]);
    }
    const char* only = !all && sep + 2 < argc ? argv[sep + 2] : nullptr;
    auto start = Clock::now();
    u32 built = 0, failed = 0, invalid = 0;
    u64 values = 0, blocks = 0;
    std::map<std::string, u32> reasons;
    for (const std::string& name : classes) {
        JClass* c = universe.Lookup(name);
        if (!c) {
            ++reasons["class did not link"];
            continue;
        }
        for (JMethod& m : c->methods) {
            if (!m.info->code || (only && symbols.Str(m.name) != only))
                continue;
            std::string err;
            auto g = HIR::BuildGraph(universe, &m, {}, err);
            if (!g) {
                ++failed;
                if (all) {
                    usize colon = err.find(": ", err.find(" @"));
                    std::string why = colon == std::string::npos ? err : err.substr(colon + 2);
                    if (getenv("RIFT_VERBOSE"))
                        std::fprintf(stderr, "%s\n", err.c_str());
                    usize sp = why.find(' ', why.find(' ') + 1);
                    ++reasons[why.substr(0, sp)];
                } else {
                    std::fprintf(stderr, "%s\n", err.c_str());
                }
                continue;
            }
            ++built;
            values += g->ValueCount();
            blocks += g->BlockCount();
            std::vector<std::string> errors;
            if (!HIR::Verify(*g, errors)) {
                ++invalid;
                if (!all || invalid <= 5) {
                    std::fprintf(stderr, "verify failed: %s.%s\n", name.c_str(), symbols.Str(m.name).data());
                    for (usize i = 0; i < errors.size() && i < 5; ++i)
                        std::fprintf(stderr, "  %s\n", errors[i].c_str());
                }
            }
            if (!all)
                std::printf("%s\n", HIR::Print(*g).c_str());
        }
    }
    if (all) {
        for (const auto& [why, n] : reasons)
            std::fprintf(stderr, "%6u  %s\n", n, why.c_str());
        std::printf("%u built, %u failed, %u invalid, %llu values, %llu blocks, %.1f ms\n", built, failed, invalid,
                    (unsigned long long)values, (unsigned long long)blocks, MsSince(start));
    }
    return failed || invalid;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && !std::strcmp(argv[1], "jar-check"))
        return JarCheck(argv[2]);
    if (argc >= 3 && !std::strcmp(argv[1], "parse-all"))
        return ParseAll(argc - 2, argv + 2);
    if (argc >= 3 && !std::strcmp(argv[1], "link-all"))
        return LinkAll(argc - 2, argv + 2);
    if (argc >= 3 && !std::strcmp(argv[1], "hir"))
        return DumpHir(argc - 2, argv + 2, false);
    if (argc >= 3 && !std::strcmp(argv[1], "hir-all"))
        return DumpHir(argc - 2, argv + 2, true);
    std::fprintf(stderr, "usage: rift <command> ...\n"
                         "  jar-check <jar>\n"
                         "  parse-all <classpath entries...>\n"
                         "  link-all <classpath entries...>\n"
                         "  hir <classpath entries...> -- <class> [method]\n"
                         "  hir-all <classpath entries...> -- <jars...>\n");
    return 2;
}
