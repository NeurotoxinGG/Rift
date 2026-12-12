#pragma once

#include "Rift/Support/Types.h"

namespace Rift {

[[noreturn]] void Fatal(const char* file, int line, const char* fmt, ...);

} // namespace Rift

#define RIFT_FATAL(...) ::Rift::Fatal(__FILE__, __LINE__, __VA_ARGS__)
#define RIFT_CHECK(cond)                                                                                               \
    do {                                                                                                               \
        if (!(cond)) [[unlikely]]                                                                                      \
            ::Rift::Fatal(__FILE__, __LINE__, "check failed: %s", #cond);                                              \
    } while (0)

#ifdef NDEBUG
#define RIFT_ASSERT(cond) ((void)0)
#else
#define RIFT_ASSERT(cond) RIFT_CHECK(cond)
#endif
