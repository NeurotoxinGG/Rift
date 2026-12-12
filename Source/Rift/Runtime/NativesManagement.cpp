#include "Rift/Runtime/NativeSupport.h"

#include <chrono>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>

namespace Rift::Runtime {

namespace {

constexpr std::string_view M = "sun/management/VMManagementImpl";

const i64 StartMillis = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
const auto StartTick = std::chrono::steady_clock::now();

u64 Zero(VmThread&, const u64*) { return 0; }
u64 Version(VmThread& t, const u64*) { return Ret(V(t).NewString(t, u"4.0")); }
u64 StartupTime(VmThread&, const u64*) { return RetLong(StartMillis); }
u64 Uptime(VmThread&, const u64*) {
    return RetLong(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - StartTick)
                       .count());
}
u64 ProcessId(VmThread&, const u64*) { return RetInt(i32(GetCurrentProcessId())); }
u64 Processors(VmThread&, const u64*) { return RetInt(i32(std::max(1u, std::thread::hardware_concurrency()))); }
u64 VmArguments(VmThread& t, const u64*) { return Ret(StringArray(t, {})); }
u64 OneThread(VmThread&, const u64*) { return RetInt(1); }

u64 GenerateSeed(VmThread&, const u64* a) {
    auto* bytes = static_cast<Array*>(ArgRef(a, 0));
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, bytes->Elements<u8>(), ULONG(bytes->length),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

} // namespace

void RegisterManagementNatives(Natives& n) {
    n.Register(M, "getVersion0", "", Version);
    n.Register(M, "initOptionalSupportFields", "", Zero);
    for (const char* f : {"isThreadContentionMonitoringEnabled", "isThreadCpuTimeEnabled",
                          "isThreadAllocatedMemoryEnabled", "endAOTRecording", "getVerboseClass", "getVerboseGC",
                          "getTotalClassCount", "getUnloadedClassCount", "getTotalGcCpuTime", "getTotalCompileTime",
                          "getTotalThreadCount", "getDaemonThreadCount", "getSafepointCount", "getTotalSafepointTime",
                          "getSafepointSyncTime", "getTotalApplicationNonStoppedTime", "getLoadedClassSize",
                          "getUnloadedClassSize", "getClassLoadingTime", "getMethodDataSize",
                          "getInitializedClassCount", "getClassInitializationTime", "getClassVerificationTime"})
        n.Register(M, f, "", Zero);
    n.Register(M, "getLiveThreadCount", "", OneThread);
    n.Register(M, "getPeakThreadCount", "", OneThread);
    n.Register(M, "getProcessId", "", ProcessId);
    n.Register(M, "getVmArguments0", "", VmArguments);
    n.Register(M, "getStartupTime", "", StartupTime);
    n.Register(M, "getUptime0", "", Uptime);
    n.Register(M, "getAvailableProcessors", "", Processors);
    n.Register("sun/security/provider/NativeSeedGenerator", "nativeGenerateSeed", "([B)Z", GenerateSeed);
}

} // namespace Rift::Runtime
