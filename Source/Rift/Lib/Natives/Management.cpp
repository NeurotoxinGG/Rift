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

// SecureRandom.getSeed(n): seed bytes from the system's generator, without the class library's seed generator and
// the security providers behind it.
u64 GetSeed(VmThread& t, const u64* a) {
    i32 n = i32(a[0]);
    if (n < 0)
        return Throw(t, "java/lang/IllegalArgumentException", "numBytes cannot be negative");
    Vm& vm = V(t);
    auto* bytes = static_cast<Array*>(vm.NewArray(t, vm.wk.byteArray, n));
    if (!bytes)
        return 0;
    if (n && !BCRYPT_SUCCESS(BCryptGenRandom(nullptr, bytes->Elements<u8>(), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        return Throw(t, "java/lang/InternalError", "no system random generator");
    return Ret(bytes);
}

} // namespace

void RegisterManagementNatives(Natives& n) {
    n.Register("java/security/SecureRandom", "getSeed", "(I)[B", GetSeed);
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
