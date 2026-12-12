#include "Rift/Support/BootTrace.h"

#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <chrono>
#endif

namespace Rift {

#ifdef _WIN32
// Milliseconds since the process was created, so the marks include loading the executable.
static double Now() {
    static const ULONGLONG created = [] {
        FILETIME c, e, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
        return ULARGE_INTEGER{{c.dwLowDateTime, c.dwHighDateTime}}.QuadPart;
    }();
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    return double(ULARGE_INTEGER{{now.dwLowDateTime, now.dwHighDateTime}}.QuadPart - created) / 1e4;
}
#else
static double Now() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
#endif

void BootMark(const char* what) {
    static const bool on = std::getenv("RIFT_BOOT_TRACE") != nullptr;
    if (on)
        std::fprintf(stderr, "[boot] %8.2f ms  %s\n", Now(), what);
}

} // namespace Rift
