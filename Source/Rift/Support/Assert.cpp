#include "Rift/Support/Assert.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>

namespace Rift {

void Fatal(const char* file, int line, const char* fmt, ...) {
    std::fprintf(stderr, "rift: fatal at %s:%d: ", file, line);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fputc('\n', stderr);
    std::fflush(stderr);
    std::abort();
}

} // namespace Rift
