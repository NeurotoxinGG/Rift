#include "Rift/Cli/Command.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/Driver/Commands.h"

namespace {

constexpr std::string_view ColorChoices[] = {"auto", "always", "never"};

} // namespace

int main(int argc, char** argv) {
    using namespace Rift::Cli;
    App app("rift", "0.1.0", "Ahead-of-time compiler for Java bytecode");
    app.AddGlobal({.name = "color", .kind = OptionKind::Value, .valueName = "when", .help = "Colorize output",
                   .defaultValue = "auto", .choices = ColorChoices});
    app.AddGlobal({.name = "quiet", .shortName = 'q', .help = "Only print errors"});
    app.AddGlobal({.name = "verbose", .shortName = 'v', .help = "Print detailed diagnostics"});
    app.AddGlobal({.name = "help", .shortName = 'h', .help = "Print help"});
    app.AddGlobal({.name = "version", .shortName = 'V', .help = "Print version"});
    Rift::Driver::RegisterCommands(app);
    int code = app.Run(argc, argv);
    Diagnostics::Get().Summary();
    return code;
}
