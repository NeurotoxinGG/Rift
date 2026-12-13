#include "Rift/Driver/BuildCommand.h"

#include "Rift/Analysis/PointsTo.h"
#include "Rift/Cli/Command.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/Cli/Progress.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Driver/Bundle.h"
#include "Rift/Driver/ClassPathOptions.h"
#include "Rift/Link/Linker.h"
#include "Rift/Runtime/Image.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/Jit.h"
#include "Rift/Runtime/Vm.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <cstdio>
#include <format>
#include <fstream>
#include <unordered_set>

namespace Rift::Driver {

namespace {

// The class names a class file's constant pool mentions: class entries and the object types in descriptors.
void PoolClassNames(std::span<const u8> b, std::vector<std::string>& out) {
    auto u16at = [&](usize i) { return u16(b[i] << 8 | b[i + 1]); };
    if (b.size() < 10)
        return;
    u16 count = u16at(8);
    usize at = 10;
    for (u16 i = 1; i < count && at < b.size(); ++i) {
        u8 tag = b[at];
        switch (tag) {
        case 1: {
            u16 len = u16at(at + 1);
            if (at + 3 + len > b.size())
                return;
            std::string_view s(reinterpret_cast<const char*>(b.data() + at + 3), len);
            at += 3 + len;
            // A plain internal name, or the L...; types inside a descriptor or signature.
            if (s.find('/') == std::string_view::npos)
                break;
            if (s.find(';') == std::string_view::npos && s.find('(') == std::string_view::npos &&
                s.find(' ') == std::string_view::npos && s[0] != '[') {
                out.emplace_back(s);
                break;
            }
            for (usize p = 0; (p = s.find('L', p)) != std::string_view::npos;) {
                usize end = s.find_first_of(";<", p);
                if (end == std::string_view::npos)
                    break;
                // A wrong guess names no class and is skipped.
                if (p == 0 || std::string_view("([;<>)*+-:^BCDFIJSZV").find(s[p - 1]) != std::string_view::npos)
                    out.emplace_back(s.substr(p + 1, end - p - 1));
                p = end;
            }
            break;
        }
        case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18:
            at += 5;
            break;
        case 5: case 6:
            at += 9;
            ++i;
            break;
        case 7: case 8: case 16: case 19: case 20:
            at += 3;
            break;
        case 15:
            at += 4;
            break;
        default:
            return;
        }
    }
}

} // namespace

using namespace Cli;

int Build(const Args& args) {
    auto start = std::chrono::steady_clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    std::vector<std::string> entries;
    if (!ConfigureClassPath(args, cp, &entries))
        return 1;
    Universe universe(cp, symbols);
    std::string mainName(args.Positionals()[0]);
    std::replace(mainName.begin(), mainName.end(), '.', '/');
    JClass* mainClass = universe.Lookup(mainName);
    if (!mainClass) {
        Diagnostics::Get().Error("main class not found: " + mainName);
        return 1;
    }
    std::string output(args.Get("output", "app.rimg"));

    Analysis::PointsTo pta(universe);
    std::string err;
    if (!pta.AddMain(mainClass, err)) {
        Diagnostics::Get().Error(err);
        return 1;
    }
    pta.AddRuntimeRoots();
    pta.Run();
    std::vector<JMethod*> methods;
    for (const auto& m : pta.Methods())
        // Static initializers run once; the interpreter handles them without spending image space.
        if (m->method->info && m->method->info->code && !m->method->IsNative() && !m->method->IsAbstract() &&
            symbols.Str(m->method->name) != "<clinit>")
            methods.push_back(m->method);
    std::vector<JClass*> instantiated(pta.Instantiated().begin(), pta.Instantiated().end());
    // Methods a training run reached that the analysis does not see, such as reflective calls.
    std::unordered_set<JMethod*> chosen(methods.begin(), methods.end());
    for (std::string_view file : args.List("methods")) {
        std::ifstream in{std::string(file)};
        if (!in) {
            Diagnostics::Get().Error("cannot read " + std::string(file));
            return 1;
        }
        for (std::string line; std::getline(in, line);) {
            usize paren = line.find('(');
            usize dot = line.rfind('.', paren);
            if (paren == std::string::npos || dot == std::string::npos)
                continue;
            JClass* c = universe.Lookup(std::string_view(line).substr(0, dot));
            JMethod* m = c ? c->DeclaredMethod(symbols.Intern(std::string_view(line).substr(dot + 1, paren - dot - 1)),
                                               symbols.Intern(std::string_view(line).substr(paren)))
                           : nullptr;
            if (m && m->info && m->info->code && !m->IsNative() && !m->IsAbstract() &&
                symbols.Str(m->name) != "<clinit>" && chosen.insert(m).second)
                methods.push_back(m);
        }
    }

    Runtime::Vm vm(universe, cp, entries);
    return vm.RunTask([&](Runtime::VmThread& t) {
        // Every class the program can instantiate is loaded first, so class hierarchy facts the compiler uses
        // cover the whole program.
        for (JClass* c : instantiated)
            vm.Class(c);
        Runtime::Jit& jit = vm.Interp().GetJit();
        Runtime::Image image;
        u32 failed = 0;
        Progress progress;
        Task* task = progress.Add("Compiling", u32(methods.size()), "methods");
        for (JMethod* m : methods) {
            task->Advance();
            if (!vm.Class(m->owner))
                continue;
            Runtime::ImageMethod im;
            std::string why;
            static const bool trace = std::getenv("RIFT_AOT_TRACE") != nullptr;
            if (trace)
                std::fprintf(stderr, "[aot] %s.%s%s\n", std::string(symbols.Str(m->owner->name)).c_str(),
                             std::string(symbols.Str(m->name)).c_str(), std::string(symbols.Str(m->desc)).c_str());
            if (jit.CompileForImage(t, m, im, why))
                image.methods.push_back(std::move(im));
            else if (++failed; std::getenv("RIFT_AOT_FAILURES"))
                std::fprintf(stderr, "%s.%s%s: %s\n", std::string(symbols.Str(m->owner->name)).c_str(),
                             std::string(symbols.Str(m->name)).c_str(), std::string(symbols.Str(m->desc)).c_str(), why.c_str());
            t.exception = nullptr;
        }
        task->Finish(std::format("{} compiled, {} left to the interpreter", image.methods.size(), failed));
        progress.Stop();
        std::vector<u8> bytes;
        usize compiledCount = image.methods.size();
        bool exe = output.ends_with(".exe");
        if (!exe || std::getenv("RIFT_IMAGE_STATS"))
            bytes = image.Serialize();
        if (exe) {
            Bundle b;
            b.mainClass = mainName;
            b.defines.assign(args.List("define").begin(), args.List("define").end());
            b.arguments.assign(args.Rest().begin(), args.Rest().end());
            for (const std::string& e : entries) {
                std::error_code ec;
                std::vector<u8> data;
                if (std::filesystem::is_directory(e, ec)) {
                    data = JarOfDirectory(e);
                } else {
                    std::ifstream in(e, std::ios::binary);
                    data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                }
                b.jars.push_back({std::filesystem::path(e).filename().string(), std::move(data)});
            }
            // The class library classes the program was built against travel with it, so it runs without a JDK.
            // That is every class library class the program loaded, and the closure of the classes their constant
            // pools name, which covers annotation types and classes found by name in the library itself.
            std::vector<std::pair<std::string, std::vector<u8>>> library;
            std::unordered_set<std::string> seen;
            std::vector<std::string> work;
            for (JClass* c : universe.Classes())
                if (!c->IsArray() && !c->isPrimitive && cp.IsLibraryClass(c->name))
                    work.emplace_back(symbols.Str(c->name));
            while (!work.empty()) {
                std::string name = std::move(work.back());
                work.pop_back();
                if (!seen.insert(name).second)
                    continue;
                std::vector<u8> data;
                bool isLibrary = false;
                if (!cp.Read(name + ".class", data, isLibrary) || !isLibrary)
                    continue;
                PoolClassNames(data, work);
                library.emplace_back(name + ".class", std::move(data));
            }
            if (std::getenv("RIFT_IMAGE_STATS"))
                std::fprintf(stderr, "library: %zu classes\n", library.size());
            b.jars.push_back({LibraryJarName, JarOf(library)});
            Link::Linker linker;
            std::string why;
            if (!linker.Layout(image, why)) {
                Diagnostics::Get().Error(why);
                return 1;
            }
            if (std::getenv("RIFT_IMAGE_STATS"))
                std::fprintf(stderr, "linked: text %.1f MiB, %u table slots, metadata %.1f MiB\n",
                             linker.text.size() / 1048576.0, linker.slotCount, linker.metadata.size() / 1048576.0);
            compiledCount = image.methods.size();
            image.methods.clear();
            b.image = std::move(linker.metadata);
            bytes = b.Serialize();
            if (!WriteLinkedExecutable(output, linker, bytes, why)) {
                Diagnostics::Get().Error(why);
                return 1;
            }
        } else {
            std::ofstream out(output, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
            if (!out) {
                Diagnostics::Get().Error("cannot write " + output);
                return 1;
            }
        }
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::error_code sizeError;
        usize written = usize(std::filesystem::file_size(output, sizeError));
        std::printf("%s: %zu methods, %zu KiB in %.1f s\n", output.c_str(), compiledCount, written / 1024,
                    secs);
        return 0;
    });
}

} // namespace Rift::Driver
