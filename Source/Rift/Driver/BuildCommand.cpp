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
