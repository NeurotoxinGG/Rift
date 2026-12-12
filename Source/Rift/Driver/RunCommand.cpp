#include "Rift/Driver/RunCommand.h"

#include "Rift/Cli/Command.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Driver/ClassPathOptions.h"
#include "Rift/Runtime/Image.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/Jit.h"
#include "Rift/Runtime/Vm.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

namespace Rift::Driver {

using namespace Cli;

int Run(const Args& args) {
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
        for (const std::string& e : universe.Errors())
            Diagnostics::Get().Error(e);
        return 1;
    }
    std::vector<std::string> programArgs(args.Rest().begin(), args.Rest().end());
    Runtime::Vm vm(universe, cp, entries);
    for (const std::string& d : args.List("define")) {
        usize eq = d.find('=');
        vm.SetProperty(d.substr(0, eq), eq == std::string::npos ? "" : d.substr(eq + 1));
    }
    if (args.Has("image")) {
        std::string path(args.Get("image"));
        vm.SetBootHook([&vm, path](Runtime::VmThread& t) {
            std::ifstream in(path, std::ios::binary);
            std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            Runtime::Image image;
            std::string err;
            if (!in.good() && bytes.empty()) {
                Diagnostics::Get().Error("cannot read image " + path);
                return false;
            }
            if (!image.Deserialize(bytes, err)) {
                Diagnostics::Get().Error(path + ": " + err);
                return false;
            }
            Runtime::Jit& jit = vm.Interp().GetJit();
            u32 installed = 0;
            for (const Runtime::ImageMethod& m : image.methods) {
                if (jit.Install(t, m, err))
                    ++installed;
                else if (std::getenv("RIFT_IMAGE_TRACE"))
                    std::fprintf(stderr, "[image] %s\n", err.c_str());
            }
            if (std::getenv("RIFT_IMAGE_TRACE"))
                std::fprintf(stderr, "[image] installed %u of %zu methods\n", installed, image.methods.size());
            return true;
        });
    }
    return vm.Run(mainClass, programArgs);
}

} // namespace Rift::Driver
