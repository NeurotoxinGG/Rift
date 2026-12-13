#include "Rift/Driver/Bundle.h"
#include "Rift/Support/BootTrace.h"

#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#endif

// The runtime executables are made from: it runs the program embedded in it, with no compiler, interpreter or JIT.
int main(int argc, char** argv) {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    Rift::BootMark("main");
    auto payload = Rift::Driver::EmbeddedPayload();
    if (payload.empty()) {
        std::fprintf(stderr, "riftrt: no program embedded; build one with rift build -o\n");
        return 1;
    }
    return Rift::Driver::RunBundle(payload, argc, argv);
}
