#include "Rift/Lib/Natives/Support.h"

#include <chrono>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <psapi.h>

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

// Settings the beans turn on and off; Rift measures regardless.
std::atomic<bool> VerboseGc{false}, VerboseClass{false}, CpuTimeEnabled{true}, AllocatedMemoryEnabled{true},
    ContentionEnabled{false};

u64 True(VmThread&, const u64*) { return 1; }
template <std::atomic<bool>& Flag> u64 Get(VmThread&, const u64*) { return Flag.load(); }
template <std::atomic<bool>& Flag, usize Arg> u64 Set(VmThread&, const u64* a) {
    Flag = a[Arg] & 1;
    return 0;
}

u64 InitOptionalSupportFields(VmThread& t, const u64*) {
    Vm& vm = V(t);
    RClass* c = vm.Class("sun/management/VMManagementImpl");
    for (const char* f : {"compTimeMonitoringSupport", "currentThreadCpuTimeSupport", "otherThreadCpuTimeSupport",
                          "threadAllocatedMemorySupport", "objectMonitorUsageSupport", "synchronizerUsageSupport"})
        if (JField* field = vm.FindField(c->jc, f))
            *vm.StaticAddress(field) = 1;
    return 0;
}

u64 LiveThreads(VmThread& t, const u64*) {
    i32 n = 0;
    V(t).ForEachThread([&](VmThread& o) { n += o.javaThread != nullptr; });
    return RetInt(n);
}

u64 DaemonThreads(VmThread& t, const u64*) {
    i32 n = 0;
    V(t).ForEachThread([&](VmThread& o) { n += o.javaThread && o.daemon; });
    return RetInt(n);
}

u64 PeakThreads(VmThread& t, const u64*) { return RetInt(i32(V(t).PeakThreads())); }
u64 TotalThreads(VmThread& t, const u64*) { return RetLong(i64(V(t).StartedThreads())); }
u64 ResetPeakThreads(VmThread& t, const u64*) {
    V(t).ResetPeakThreads();
    return 0;
}
u64 ClassCount(VmThread& t, const u64*) { return RetLong(i64(V(t).ClassCount())); }
u64 InitializedClasses(VmThread& t, const u64*) {
    i64 n = 0;
    V(t).ForEachClass([&](RClass& c) { n += c.init == InitState::Initialized; });
    return RetLong(n);
}
u64 GcCpuTime(VmThread& t, const u64*) {
    Heap& h = V(t).GetHeap();
    return RetLong(std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::duration(h.YoungTime() + h.FullTime()))
                       .count());
}
u64 CompileTime(VmThread&, const u64*) { return 0; }

// Memory pools and managers: the nursery and the old space on the heap, compiled code and metadata off it, the
// scavenger and the full collector managing the heap pools.
enum Pool { Nursery, Old, CodeAndMetadata, PoolCount };
enum Manager { Scavenger, FullCollector, CodeManager, ManagerCount };
constexpr const char* PoolNames[] = {"Rift Nursery", "Rift Old Space", "Rift Code and Metadata"};
constexpr const char* ManagerNames[] = {"Rift Scavenger", "Rift Full Collector", "Rift Code Manager"};
Object* Pools[PoolCount];
Object* Managers[ManagerCount];
usize PoolPeak[PoolCount];
std::mutex BeansMutex;

i64 OffHeapUsed() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
    return i64(pmc.PrivateUsage);
}

struct Usage {
    i64 init, used, committed, max;
};

Usage PoolUsage(Vm& vm, Pool p) {
    Heap& h = vm.GetHeap();
    switch (p) {
    case Nursery: {
        i64 used = i64(h.Used() - h.OldUsed());
        return {i64(h.NurserySize()), used, std::max(used, i64(h.NurserySize())), -1};
    }
    case Old: {
        i64 used = i64(h.OldUsed());
        i64 committed = std::max(used, i64(h.Committed()) - i64(h.NurserySize()));
        return {0, used, committed, i64(h.Limit())};
    }
    default: {
        i64 used = std::max<i64>(0, OffHeapUsed() - i64(h.Committed()));
        return {0, used, used, -1};
    }
    }
}

Object* NewUsage(VmThread& t, Usage u) {
    Vm& vm = V(t);
    RClass* c = vm.Class("java/lang/management/MemoryUsage");
    if (!vm.Initialize(t, c))
        return nullptr;
    RootScope roots(t);
    Object* o = roots(vm.New(t, c));
    if (!o)
        return nullptr;
    // MemoryUsage insists init and max are -1 or at least used and committed.
    if (u.max >= 0)
        u.max = std::max(u.max, u.committed);
    u64 args[] = {Ret(o), u64(u.init), u64(u.used), u64(u.committed), u64(u.max)};
    vm.Call(t, vm.Method("java/lang/management/MemoryUsage", "<init>", "(JJJJ)V"), args, 5);
    return t.exception ? nullptr : o;
}

// Makes the beans once, through the factory the class library keeps for them.
bool MakeBeans(VmThread& t) {
    std::lock_guard lock(BeansMutex);
    if (Pools[0])
        return true;
    Vm& vm = V(t);
    constexpr std::string_view F = "sun/management/ManagementFactoryHelper";
    if (!vm.Initialize(t, vm.Class(F)))
        return false;
    RootScope roots(t);
    for (int p = 0; p < PoolCount; ++p) {
        Object* name = roots(Str(t, PoolNames[p]));
        // The nursery takes no usage threshold, its usage swinging with each scavenge; code takes no collection one.
        i64 usageThreshold = p == Nursery ? -1 : 0, gcThreshold = p == CodeAndMetadata ? -1 : 0;
        u64 args[] = {Ret(name), p != CodeAndMetadata, u64(usageThreshold), u64(gcThreshold)};
        Object* pool = reinterpret_cast<Object*>(vm.Call(
            t, vm.Method(F, "createMemoryPool", "(Ljava/lang/String;ZJJ)Ljava/lang/management/MemoryPoolMXBean;"), args,
            4));
        if (t.exception)
            return false;
        vm.Native().GlobalRefs().push_back(pool);
        Pools[p] = pool;
    }
    for (int m = 0; m < ManagerCount; ++m) {
        Object* name = roots(Str(t, ManagerNames[m]));
        Object* bean;
        if (m == CodeManager) {
            u64 args[] = {Ret(name)};
            bean = reinterpret_cast<Object*>(vm.Call(
                t, vm.Method(F, "createMemoryManager", "(Ljava/lang/String;)Ljava/lang/management/MemoryManagerMXBean;"),
                args, 1));
        } else {
            Object* type = roots(Str(t, m == Scavenger ? "Copy" : "MarkSweepCompact"));
            u64 args[] = {Ret(name), Ret(type)};
            bean = reinterpret_cast<Object*>(
                vm.Call(t,
                        vm.Method(F, "createGarbageCollector",
                                  "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/management/GarbageCollectorMXBean;"),
                        args, 2));
        }
        if (t.exception)
            return false;
        vm.Native().GlobalRefs().push_back(bean);
        Managers[m] = bean;
    }
    return true;
}

Array* BeanArray(VmThread& t, std::string_view elementClass, std::initializer_list<Object*> items) {
    Vm& vm = V(t);
    auto* a = static_cast<Array*>(vm.NewArray(t, vm.ArrayClass(vm.Class(elementClass)), i32(items.size())));
    if (a)
        std::copy(items.begin(), items.end(), a->Elements<Object*>());
    return a;
}

constexpr std::string_view PoolBean = "java/lang/management/MemoryPoolMXBean";
constexpr std::string_view ManagerBean = "java/lang/management/MemoryManagerMXBean";

u64 AllPools(VmThread& t, const u64*) {
    if (!MakeBeans(t))
        return 0;
    return Ret(BeanArray(t, PoolBean, {Pools[Nursery], Pools[Old], Pools[CodeAndMetadata]}));
}

u64 AllManagers(VmThread& t, const u64*) {
    if (!MakeBeans(t))
        return 0;
    return Ret(BeanArray(t, ManagerBean, {Managers[CodeManager], Managers[Scavenger], Managers[FullCollector]}));
}

u64 HeapUsage(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Heap& h = vm.GetHeap();
    if (a[1] & 1)
        return Ret(NewUsage(t, {i64(h.NurserySize()), i64(h.Used()), i64(std::max(h.Used(), h.Committed())),
                                i64(h.Limit())}));
    return Ret(NewUsage(t, PoolUsage(vm, CodeAndMetadata)));
}

int PoolOf(Object* bean) {
    for (int p = 0; p < PoolCount; ++p)
        if (Pools[p] == bean)
            return p;
    return -1;
}

int ManagerOf(Object* bean) {
    for (int m = 0; m < ManagerCount; ++m)
        if (Managers[m] == bean)
            return m;
    return -1;
}

u64 PoolUsage0(VmThread& t, const u64* a) {
    int p = PoolOf(ArgRef(a, 0));
    if (p < 0)
        return 0;
    Usage u = PoolUsage(V(t), Pool(p));
    PoolPeak[p] = std::max(PoolPeak[p], usize(u.used));
    return Ret(NewUsage(t, u));
}

u64 PoolPeakUsage(VmThread& t, const u64* a) {
    int p = PoolOf(ArgRef(a, 0));
    if (p < 0)
        return 0;
    Usage u = PoolUsage(V(t), Pool(p));
    if (p == Nursery)
        PoolPeak[p] = std::max(PoolPeak[p], usize(i64(V(t).GetHeap().PeakUsed()) - u.used + u.used));
    PoolPeak[p] = std::max(PoolPeak[p], usize(u.used));
    u.used = i64(PoolPeak[p]);
    u.committed = std::max(u.committed, u.used);
    return Ret(NewUsage(t, u));
}

u64 PoolResetPeak(VmThread& t, const u64* a) {
    if (int p = PoolOf(ArgRef(a, 0)); p >= 0)
        PoolPeak[p] = usize(PoolUsage(V(t), Pool(p)).used);
    return 0;
}

// What the pool held after the last collection: the nursery is empty then, the old space holds what survived.
u64 PoolCollectionUsage(VmThread& t, const u64* a) {
    int p = PoolOf(ArgRef(a, 0));
    if (p < 0 || p == CodeAndMetadata)
        return 0;
    Usage u = PoolUsage(V(t), Pool(p));
    if (p == Nursery)
        u.used = 0;
    return Ret(NewUsage(t, u));
}

u64 PoolManagers(VmThread& t, const u64* a) {
    int p = PoolOf(ArgRef(a, 0));
    if (p == CodeAndMetadata)
        return Ret(BeanArray(t, ManagerBean, {Managers[CodeManager]}));
    if (p == Nursery)
        return Ret(BeanArray(t, ManagerBean, {Managers[Scavenger], Managers[FullCollector]}));
    return Ret(BeanArray(t, ManagerBean, {Managers[FullCollector]}));
}

u64 ManagerPools(VmThread& t, const u64* a) {
    int m = ManagerOf(ArgRef(a, 0));
    if (m == CodeManager)
        return Ret(BeanArray(t, PoolBean, {Pools[CodeAndMetadata]}));
    if (m == Scavenger)
        return Ret(BeanArray(t, PoolBean, {Pools[Nursery]}));
    return Ret(BeanArray(t, PoolBean, {Pools[Nursery], Pools[Old]}));
}

u64 Ignore(VmThread&, const u64*) { return 0; }

u64 CollectionCount(VmThread& t, const u64* a) {
    Heap& h = V(t).GetHeap();
    int m = ManagerOf(ArgRef(a, 0));
    // A full collection scavenges first; that counts as part of it.
    return RetLong(m == Scavenger ? i64(h.YoungCollections()) - i64(h.FullCollections())
                   : m == FullCollector ? i64(h.FullCollections())
                                        : 0);
}

u64 CollectionTime(VmThread& t, const u64* a) {
    Heap& h = V(t).GetHeap();
    int m = ManagerOf(ArgRef(a, 0));
    i64 ticks = m == Scavenger ? h.YoungTime() : m == FullCollector ? h.FullTime() : 0;
    return RetLong(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::duration(ticks)).count());
}

// Threads, found by their Java id.

i64 Tid(VmThread& t, Object* javaThread) { return javaThread->At<i64>(Off(t, "java/lang/Thread", "tid")); }

VmThread* ThreadById(VmThread& t, i64 id) {
    if (id == 0)
        return &t;
    VmThread* found = nullptr;
    V(t).ForEachThread([&](VmThread& o) {
        if (o.javaThread && Tid(t, o.javaThread) == id)
            found = &o;
    });
    return found;
}

// Kernel and user time of the thread, in nanoseconds; -1 for one that is not alive.
std::pair<i64, i64> CpuTimes(VmThread* th) {
    if (!th || !th->osId)
        return {-1, -1};
    HANDLE h = th->osId == GetCurrentThreadId() ? GetCurrentThread()
                                                : OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, th->osId);
    if (!h)
        return {-1, -1};
    FILETIME created, exited, kernel, user;
    BOOL ok = GetThreadTimes(h, &created, &exited, &kernel, &user);
    if (h != GetCurrentThread())
        CloseHandle(h);
    if (!ok)
        return {-1, -1};
    auto ns = [](FILETIME f) { return i64((u64(f.dwHighDateTime) << 32 | f.dwLowDateTime) * 100); };
    return {ns(kernel), ns(user)};
}

u64 ThreadTotalCpu(VmThread& t, const u64* a) {
    auto [kernel, user] = CpuTimes(ThreadById(t, ArgLong(a, 0)));
    return RetLong(kernel < 0 ? -1 : kernel + user);
}

u64 ThreadUserCpu(VmThread& t, const u64* a) { return RetLong(CpuTimes(ThreadById(t, ArgLong(a, 0))).second); }

i64 Allocated(VmThread* th) {
    if (!th)
        return -1;
    i64 n = i64(th->allocated.load(std::memory_order_relaxed));
    // Less what is left in the thread's buffer.
    if (th->tlab.end && th->tlab.top)
        n -= i64(th->tlab.end - th->tlab.top);
    return std::max<i64>(n, 0);
}

u64 ThreadAllocated(VmThread& t, const u64* a) { return RetLong(Allocated(ThreadById(t, ArgLong(a, 0)))); }

template <i64 (*Measure)(VmThread*)> u64 ForEachId(VmThread& t, const u64* a) {
    auto* ids = static_cast<Array*>(ArgRef(a, 0));
    auto* out = static_cast<Array*>(ArgRef(a, 1));
    for (i32 i = 0; i < ids->length && i < out->length; ++i)
        out->Elements<i64>()[i] = Measure(ThreadById(t, ids->Elements<i64>()[i]));
    return 0;
}

i64 TotalCpu(VmThread* th) {
    auto [kernel, user] = CpuTimes(th);
    return kernel < 0 ? -1 : kernel + user;
}
i64 UserCpu(VmThread* th) { return CpuTimes(th).second; }

u64 TotalAllocated(VmThread& t, const u64*) {
    i64 n = 0;
    V(t).ForEachThread([&](VmThread& o) { n += Allocated(&o); });
    return RetLong(n);
}

u64 ManagedThreads(VmThread& t, const u64*) {
    Vm& vm = V(t);
    std::vector<Object*> threads;
    vm.ForEachThread([&](VmThread& o) {
        if (o.javaThread)
            threads.push_back(o.javaThread);
    });
    auto* a = vm.NewArray(t, vm.ArrayClass(vm.wk.thread), i32(threads.size()));
    for (usize i = 0; a && i < threads.size(); ++i)
        a->Elements<Object*>()[i] = threads[i];
    return Ret(a);
}

// A ThreadInfo for a live thread: its state and stack, with no lock or contention statistics.
Object* NewThreadInfo(VmThread& t, Object* javaThread, i32 maxDepth, bool withLocks) {
    Vm& vm = V(t);
    RClass* c = vm.Class("java/lang/management/ThreadInfo");
    if (!vm.Initialize(t, c))
        return nullptr;
    RootScope roots(t);
    roots(javaThread);
    Object* trace = nullptr;
    if (maxDepth != 0) {
        trace = roots(ThreadStackTrace(t, javaThread));
        if (t.exception)
            return nullptr;
        if (trace && maxDepth > 0 && static_cast<Array*>(trace)->length > maxDepth) {
            auto* full = static_cast<Array*>(trace);
            auto* cut = static_cast<Array*>(roots(vm.NewArray(t, full->klass, maxDepth)));
            if (!cut)
                return nullptr;
            std::copy_n(full->Elements<Object*>(), maxDepth, cut->Elements<Object*>());
            trace = cut;
        }
    }
    if (!trace) {
        trace = roots(vm.NewArray(t, vm.ArrayClass(vm.Class("java/lang/StackTraceElement")), 0));
        if (!trace)
            return nullptr;
    }
    Object* holder = javaThread->At<Object*>(Off(t, "java/lang/Thread", "holder"));
    i32 status = holder ? holder->At<i32>(Off(t, "java/lang/Thread$FieldHolder", "threadStatus")) : 0;
    Object* info = roots(vm.New(t, c));
    if (!info)
        return nullptr;
    if (withLocks) {
        Object* monitors = roots(vm.NewArray(t, vm.wk.objectArray, 0));
        Object* depths = roots(vm.NewArray(t, vm.ArrayClass(vm.PrimitiveClass(BasicType::Int)), 0));
        Object* synchronizers = roots(vm.NewArray(t, vm.wk.objectArray, 0));
        if (!monitors || !depths || !synchronizers)
            return nullptr;
        u64 args[] = {Ret(info), Ret(javaThread), u64(status), 0, 0, 0, u64(-1), 0, u64(-1),
                      Ret(trace), Ret(monitors), Ret(depths), Ret(synchronizers)};
        vm.Call(t,
                vm.Method("java/lang/management/ThreadInfo", "<init>",
                          "(Ljava/lang/Thread;ILjava/lang/Object;Ljava/lang/Thread;JJJJ[Ljava/lang/StackTraceElement;"
                          "[Ljava/lang/Object;[I[Ljava/lang/Object;)V"),
                args, 13);
    } else {
        u64 args[] = {Ret(info), Ret(javaThread), u64(status), 0, 0, 0, u64(-1), 0, u64(-1), Ret(trace)};
        vm.Call(t,
                vm.Method("java/lang/management/ThreadInfo", "<init>",
                          "(Ljava/lang/Thread;ILjava/lang/Object;Ljava/lang/Thread;JJJJ[Ljava/lang/StackTraceElement;)V"),
                args, 10);
    }
    return t.exception ? nullptr : info;
}

u64 ThreadInfo1(VmThread& t, const u64* a) {
    auto* ids = static_cast<Array*>(ArgRef(a, 0));
    i32 maxDepth = ArgInt(a, 1);
    auto* out = static_cast<Array*>(ArgRef(a, 2));
    RootScope roots(t);
    roots(ids), roots(out);
    for (i32 i = 0; i < ids->length && i < out->length; ++i) {
        VmThread* th = ThreadById(t, ids->Elements<i64>()[i]);
        if (!th || !th->javaThread)
            continue;
        Object* info = NewThreadInfo(t, th->javaThread, maxDepth, false);
        if (t.exception)
            return 0;
        out->Elements<Object*>()[i] = info;
    }
    return 0;
}

u64 DumpThreadInfos(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    auto* ids = static_cast<Array*>(ArgRef(a, 0));
    i32 maxDepth = ArgInt(a, 3);
    RootScope roots(t);
    roots(ids);
    std::vector<Object*> threads;
    if (ids) {
        for (i32 i = 0; i < ids->length; ++i) {
            VmThread* th = ThreadById(t, ids->Elements<i64>()[i]);
            threads.push_back(th ? th->javaThread : nullptr);
        }
    } else {
        vm.ForEachThread([&](VmThread& o) {
            if (o.javaThread)
                threads.push_back(o.javaThread);
        });
    }
    for (Object*& th : threads)
        roots(th);
    auto* out = static_cast<Array*>(
        roots(vm.NewArray(t, vm.ArrayClass(vm.Class("java/lang/management/ThreadInfo")), i32(threads.size()))));
    if (!out)
        return 0;
    for (usize i = 0; i < threads.size(); ++i) {
        if (!threads[i])
            continue;
        Object* info = NewThreadInfo(t, threads[i], maxDepth, true);
        if (t.exception)
            return 0;
        out->Elements<Object*>()[i] = info;
    }
    return Ret(out);
}

u64 Null(VmThread&, const u64*) { return 0; }

// jdk.management's OperatingSystemImpl.

u64 CommittedVirtual(VmThread&, const u64*) { return RetLong(OffHeapUsed()); }

MEMORYSTATUSEX MemoryStatus() {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    GlobalMemoryStatusEx(&m);
    return m;
}

u64 TotalMemory(VmThread&, const u64*) { return RetLong(i64(MemoryStatus().ullTotalPhys)); }
u64 FreeMemory(VmThread&, const u64*) { return RetLong(i64(MemoryStatus().ullAvailPhys)); }
u64 TotalSwap(VmThread&, const u64*) { return RetLong(i64(MemoryStatus().ullTotalPageFile)); }
u64 FreeSwap(VmThread&, const u64*) { return RetLong(i64(MemoryStatus().ullAvailPageFile)); }

u64 FileTimeTicks(FILETIME f) { return u64(f.dwHighDateTime) << 32 | f.dwLowDateTime; }

u64 ProcessCpuTime(VmThread&, const u64*) {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        return RetLong(-1);
    return RetLong(i64((FileTimeTicks(kernel) + FileTimeTicks(user)) * 100));
}

u64 RetDouble(double d) { return std::bit_cast<u64>(d); }

// Loads over the time since the previous call; the first call measures from the start of the process.
u64 SystemCpuLoad(VmThread&, const u64*) {
    static std::mutex mu;
    static u64 lastIdle, lastTotal;
    FILETIME idle, kernel, user;
    if (!GetSystemTimes(&idle, &kernel, &user))
        return RetDouble(-1);
    std::lock_guard lock(mu);
    u64 i = FileTimeTicks(idle), total = FileTimeTicks(kernel) + FileTimeTicks(user);
    u64 di = i - lastIdle, dt = total - lastTotal;
    lastIdle = i, lastTotal = total;
    return RetDouble(dt ? std::clamp(1.0 - double(di) / double(dt), 0.0, 1.0) : 0.0);
}

u64 ProcessCpuLoad(VmThread&, const u64*) {
    static std::mutex mu;
    static u64 lastProcess, lastWall;
    FILETIME created, exited, kernel, user, now;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        return RetDouble(-1);
    GetSystemTimeAsFileTime(&now);
    std::lock_guard lock(mu);
    u64 process = FileTimeTicks(kernel) + FileTimeTicks(user), wall = FileTimeTicks(now);
    if (!lastWall)
        lastWall = FileTimeTicks(created);
    u64 dp = process - lastProcess, dw = (wall - lastWall) * std::max(1u, std::thread::hardware_concurrency());
    lastProcess = process, lastWall = wall;
    return RetDouble(dw ? std::clamp(double(dp) / double(dw), 0.0, 1.0) : 0.0);
}

// The VM options HotSpot reports: Rift has none to read or set.
u64 NoFlags(VmThread& t, const u64*) { return Ret(StringArray(t, {})); }
u64 NoSuchFlag(VmThread& t, const u64* a) {
    return Throw(t, "java/lang/IllegalArgumentException",
                 "VM option \"" + Utf8(t, ArgRef(a, 0)) + "\" does not exist");
}

u64 NoCommands(VmThread& t, const u64*) { return Ret(StringArray(t, {})); }
u64 NoCommandInfo(VmThread& t, const u64*) {
    Vm& vm = V(t);
    return Ret(vm.NewArray(t, vm.ArrayClass(vm.Class("com/sun/management/internal/DiagnosticCommandInfo")), 0));
}
u64 UnknownCommand(VmThread& t, const u64* a) {
    std::string command = Utf8(t, ArgRef(a, 1));
    return Throw(t, "java/lang/IllegalArgumentException",
                 "Unknown diagnostic command: " + command.substr(0, command.find(' ')));
}

u64 DumpHeap(VmThread& t, const u64*) {
    return Throw(t, "java/io/IOException", "heap dumps are not supported by this runtime");
}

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
    n.Register(M, "initOptionalSupportFields", "", InitOptionalSupportFields);
    n.Register(M, "isThreadContentionMonitoringEnabled", "", Get<ContentionEnabled>);
    n.Register(M, "isThreadCpuTimeEnabled", "", Get<CpuTimeEnabled>);
    n.Register(M, "isThreadAllocatedMemoryEnabled", "", Get<AllocatedMemoryEnabled>);
    n.Register(M, "getVerboseClass", "", Get<VerboseClass>);
    n.Register(M, "getVerboseGC", "", Get<VerboseGc>);
    n.Register(M, "getTotalClassCount", "", ClassCount);
    n.Register(M, "getInitializedClassCount", "", InitializedClasses);
    n.Register(M, "getTotalGcCpuTime", "", GcCpuTime);
    n.Register(M, "getTotalCompileTime", "", CompileTime);
    n.Register(M, "getTotalThreadCount", "", TotalThreads);
    n.Register(M, "getDaemonThreadCount", "", DaemonThreads);
    n.Register(M, "getLiveThreadCount", "", LiveThreads);
    n.Register(M, "getPeakThreadCount", "", PeakThreads);
    // Rift unloads no classes and has no safepoint statistics; HotSpot's own counters for these are zero too
    // unless its performance data is on.
    for (const char* f : {"endAOTRecording", "getUnloadedClassCount", "getSafepointCount", "getTotalSafepointTime",
                          "getSafepointSyncTime", "getTotalApplicationNonStoppedTime", "getLoadedClassSize",
                          "getUnloadedClassSize", "getClassLoadingTime", "getMethodDataSize",
                          "getClassInitializationTime", "getClassVerificationTime"})
        n.Register(M, f, "", Zero);
    n.Register(M, "getProcessId", "", ProcessId);
    n.Register(M, "getVmArguments0", "", VmArguments);
    n.Register(M, "getStartupTime", "", StartupTime);
    n.Register(M, "getUptime0", "", Uptime);
    n.Register(M, "getAvailableProcessors", "", Processors);
    n.Register("sun/security/provider/NativeSeedGenerator", "nativeGenerateSeed", "([B)Z", GenerateSeed);

    n.Register("sun/management/ClassLoadingImpl", "setVerboseClass", "(Z)V", Set<VerboseClass, 0>);
    constexpr std::string_view Mem = "sun/management/MemoryImpl";
    n.Register(Mem, "getMemoryPools0", "", AllPools);
    n.Register(Mem, "getMemoryManagers0", "", AllManagers);
    n.Register(Mem, "getMemoryUsage0", "(Z)Ljava/lang/management/MemoryUsage;", HeapUsage);
    n.Register(Mem, "setVerboseGC", "(Z)V", Set<VerboseGc, 1>);
    constexpr std::string_view P = "sun/management/MemoryPoolImpl";
    n.Register(P, "getUsage0", "", PoolUsage0);
    n.Register(P, "getPeakUsage0", "", PoolPeakUsage);
    n.Register(P, "getCollectionUsage0", "", PoolCollectionUsage);
    n.Register(P, "resetPeakUsage0", "", PoolResetPeak);
    n.Register(P, "getMemoryManagers0", "", PoolManagers);
    // Thresholds are kept by the beans themselves; Rift raises no low-memory notifications.
    for (const char* f : {"setUsageThreshold0", "setCollectionThreshold0", "setPoolUsageSensor", "setPoolCollectionSensor"})
        n.Register(P, f, "", Ignore);
    n.Register("sun/management/MemoryManagerImpl", "getMemoryPools0", "", ManagerPools);
    n.Register("sun/management/GarbageCollectorImpl", "getCollectionCount", "()J", CollectionCount);
    n.Register("sun/management/GarbageCollectorImpl", "getCollectionTime", "()J", CollectionTime);
    n.Register("sun/management/HotspotThread", "getInternalThreadCount", "()I", Zero);
    n.Register("sun/management/HotspotThread", "getInternalThreadTimes0", "", Zero);

    constexpr std::string_view T = "sun/management/ThreadImpl";
    n.Register(T, "getThreads", "", ManagedThreads);
    n.Register(T, "getThreadInfo1", "", ThreadInfo1);
    n.Register(T, "dumpThreads0", "", DumpThreadInfos);
    n.Register(T, "getThreadTotalCpuTime0", "(J)J", ThreadTotalCpu);
    n.Register(T, "getThreadUserCpuTime0", "(J)J", ThreadUserCpu);
    n.Register(T, "getThreadAllocatedMemory0", "(J)J", ThreadAllocated);
    n.Register(T, "getThreadTotalCpuTime1", "([J[J)V", ForEachId<TotalCpu>);
    n.Register(T, "getThreadUserCpuTime1", "([J[J)V", ForEachId<UserCpu>);
    n.Register(T, "getThreadAllocatedMemory1", "([J[J)V", ForEachId<Allocated>);
    n.Register(T, "getTotalThreadAllocatedMemory", "()J", TotalAllocated);
    n.Register(T, "setThreadCpuTimeEnabled0", "(Z)V", Set<CpuTimeEnabled, 0>);
    n.Register(T, "setThreadAllocatedMemoryEnabled0", "(Z)V", Set<AllocatedMemoryEnabled, 0>);
    n.Register(T, "setThreadContentionMonitoringEnabled0", "(Z)V", Set<ContentionEnabled, 0>);
    // Locks are thin words without owners the VM could walk, so no deadlock is ever reported.
    n.Register(T, "findMonitorDeadlockedThreads0", "", Null);
    n.Register(T, "findDeadlockedThreads0", "", Null);
    n.Register(T, "resetPeakThreadCount0", "", ResetPeakThreads);
    n.Register(T, "resetContentionTimes0", "", Ignore);

    constexpr std::string_view Os = "com/sun/management/internal/OperatingSystemImpl";
    n.Register(Os, "initialize0", "", Ignore);
    n.Register(Os, "getCommittedVirtualMemorySize0", "", CommittedVirtual);
    n.Register(Os, "getTotalMemorySize0", "", TotalMemory);
    n.Register(Os, "getFreeMemorySize0", "", FreeMemory);
    n.Register(Os, "getTotalSwapSpaceSize0", "", TotalSwap);
    n.Register(Os, "getFreeSwapSpaceSize0", "", FreeSwap);
    n.Register(Os, "getProcessCpuTime0", "", ProcessCpuTime);
    n.Register(Os, "getCpuLoad0", "", SystemCpuLoad);
    n.Register(Os, "getProcessCpuLoad0", "", ProcessCpuLoad);
    constexpr std::string_view Flag = "com/sun/management/internal/Flag";
    n.Register(Flag, "initialize", "", Ignore);
    n.Register(Flag, "getAllFlagNames", "", NoFlags);
    n.Register(Flag, "getFlags", "", Zero);
    n.Register(Flag, "getInternalFlagCount", "", Zero);
    for (const char* f : {"setLongValue", "setDoubleValue", "setBooleanValue", "setStringValue"})
        n.Register(Flag, f, "", NoSuchFlag);
    constexpr std::string_view Dc = "com/sun/management/internal/DiagnosticCommandImpl";
    n.Register(Dc, "setNotificationEnabled", "", Ignore);
    n.Register(Dc, "getDiagnosticCommands", "", NoCommands);
    n.Register(Dc, "getDiagnosticCommandInfo", "", NoCommandInfo);
    n.Register(Dc, "executeDiagnosticCommand", "", UnknownCommand);
    n.Register("com/sun/management/internal/GarbageCollectorExtImpl", "setNotificationEnabled", "", Ignore);
    constexpr std::string_view Gi = "com/sun/management/internal/GcInfoBuilder";
    n.Register(Gi, "getNumGcExtAttributes", "", Zero);
    n.Register(Gi, "fillGcAttributeInfo", "", Ignore);
    n.Register(Gi, "getLastGcInfo0", "", Null);
    n.Register("com/sun/management/internal/HotSpotDiagnostic", "dumpHeap0", "", DumpHeap);
}

} // namespace Rift::Runtime
