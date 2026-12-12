#include "Rift/Cli/Command.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/Driver/Bundle.h"
#include "Rift/Driver/Commands.h"
#include "Rift/Support/BootTrace.h"

#include <cstdlib>

#ifdef _WIN32
#include <crtdbg.h>
#include <windows.h>
#endif

namespace {

constexpr std::string_view ColorChoices[] = {"auto", "always", "never"};

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#ifdef _DEBUG
    for (int kind : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
        _CrtSetReportMode(kind, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(kind, _CRTDBG_FILE_STDERR);
    }
#endif
#endif
    Rift::BootMark("main");
    if (auto payload = Rift::Driver::EmbeddedPayload(); !payload.empty())
        return Rift::Driver::RunBundle(payload, argc, argv);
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
