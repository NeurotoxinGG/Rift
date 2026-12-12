#include "Rift/Driver/RunCommand.h"

#include "Rift/Cli/Command.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Driver/ClassPathOptions.h"
#include "Rift/Runtime/Vm.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>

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
    return vm.Run(mainClass, programArgs);
}

} // namespace Rift::Driver
