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

static const bool g_on = std::getenv("RIFT_BOOT_TRACE") != nullptr;
static thread_local unsigned g_depth = 0;
static double g_timed = 0;
static unsigned g_count = 0;

BootTimer::BootTimer() : m_start(g_on && g_depth++ == 0 ? Now() : 0) {}

BootTimer::~BootTimer() {
    if (!g_on)
        return;
    ++g_count;
    if (--g_depth == 0)
        g_timed += Now() - m_start;
}

void BootMark(const char* what) {
    if (g_on)
        std::fprintf(stderr, "[boot] %8.2f ms  %s  (class loading %.2f ms, %u classes)\n", Now(), what, g_timed,
                     g_count);
}

} // namespace Rift
