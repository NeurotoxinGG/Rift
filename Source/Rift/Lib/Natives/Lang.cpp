#include "Rift/Runtime/HeapArchive.h"
#include "Rift/Runtime/NativeSupport.h"
#include "Rift/Runtime/NpeMessage.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Rift::Runtime {

namespace {

u64 Noop(VmThread&, const u64*) { return 0; }
u64 False(VmThread&, const u64*) { return 0; }
u64 Null(VmThread&, const u64*) { return 0; }

// While an executable saves its heap archive the library takes its dump paths, which record what it builds.
u64 CdsConfigStatus(VmThread& t, const u64*) {
    constexpr u64 DumpingStaticArchive = 1 << 3;
    return V(t).DumpingHeap() ? DumpingStaticArchive : 0;
}

u64 RandomSeedForDumping(VmThread& t, const u64*) { return V(t).DumpingHeap() ? 0x5269667448656170ull : 0; }

u64 InitializeFromArchive(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    RClass* c = vm.FromMirror(ArgRef(a, 0));
    if (std::getenv("RIFT_ARCHIVE_TRACE"))
        std::fprintf(stderr, "[archive] %s asks (booted %d)\n", c ? std::string(c->Name()).c_str() : "?", vm.Booted());
    if (HeapArchive* archive = c ? vm.Archive(t) : nullptr)
        archive->InitializeFrom(vm, t, c);
    return 0;
}

u64 DefineArchivedModules(VmThread& t, const u64*) {
    if (HeapArchive* archive = V(t).Archive(t))
        archive->DefineModules(V(t), t);
    return 0;
}

// java.lang.Object

u64 GetClass(VmThread& t, const u64* a) {
    RClass* c = ArgRef(a, 0)->klass;
    if (Object* m = std::atomic_ref(c->mirror).load(std::memory_order_acquire))
        return Ret(m);
    VmScope scope(t);
    return Ret(V(t).Mirror(t, c));
}
u64 HashCode(VmThread& t, const u64* a) { return RetInt(i32(V(t).IdentityHash(ArgRef(a, 0)))); }
u64 IdentityHashCode(VmThread& t, const u64* a) {
    Object* o = ArgRef(a, 0);
    return o ? RetInt(i32(V(t).IdentityHash(o))) : 0;
}

u64 Clone(VmThread& t, const u64* a) {
    Object* o = ArgRef(a, 0);
    Vm& vm = V(t);
    if (!o->klass->isArray && !vm.IsAssignable(o->klass, vm.Class("java/lang/Cloneable")))
        return Throw(t, "java/lang/CloneNotSupportedException", o->klass->Name());
    return Ret(vm.Clone(t, o));
}

u64 Notify(VmThread& t, const u64* a) { return V(t).Notify(t, ArgRef(a, 0), false), 0; }
u64 NotifyAll(VmThread& t, const u64* a) { return V(t).Notify(t, ArgRef(a, 0), true), 0; }
u64 Wait0(VmThread& t, const u64* a) { return V(t).Wait(t, ArgRef(a, 0), ArgLong(a, 1)), 0; }

// java.lang.System

u64 CurrentTimeMillis(VmThread&, const u64*) {
    using namespace std::chrono;
    return RetLong(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

u64 NanoTime(VmThread&, const u64*) {
    using namespace std::chrono;
    return RetLong(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

u64 ArrayCopy(VmThread& t, const u64* a) {
    auto* src = static_cast<Array*>(ArgRef(a, 0));
    i32 sp = ArgInt(a, 1);
    auto* dst = static_cast<Array*>(ArgRef(a, 2));
    i32 dp = ArgInt(a, 3), len = ArgInt(a, 4);
    if (!src || !dst)
        return Throw(t, "java/lang/NullPointerException");
    if (!src->klass->isArray || !dst->klass->isArray)
        return Throw(t, "java/lang/ArrayStoreException", "arraycopy: argument type mismatch");
    if (src->klass->elemType != dst->klass->elemType)
        return Throw(t, "java/lang/ArrayStoreException", "arraycopy: type mismatch");
    if (sp < 0 || dp < 0 || len < 0 || i64(sp) + len > src->length || i64(dp) + len > dst->length)
        return Throw(t, "java/lang/ArrayIndexOutOfBoundsException",
                     std::format("arraycopy: last source index {} out of bounds for length {}", i64(sp) + len,
                                 src->length));
    u32 shift = src->klass->elemShift;
    if (src->klass->elemType == BasicType::Object) {
        // References move a word at a time, so threads reading either array never see half of one.
        Object** s = src->Elements<Object*>() + sp;
        Object** d = dst->Elements<Object*>() + dp;
        if (src->klass != dst->klass) {
            VmScope scope(t);
            if (!V(t).IsAssignable(src->klass->component, dst->klass->component)) {
                for (i32 i = 0; i < len; ++i) {
                    Object* o = s[i];
                    if (o && !V(t).IsAssignable(o->klass, dst->klass->component))
                        return Throw(t, "java/lang/ArrayStoreException", "arraycopy: element type mismatch");
                    d[i] = o;
                }
                return 0;
            }
        }
        if (d < s || d >= s + len) {
            for (i32 i = 0; i < len; ++i)
                std::atomic_ref(d[i]).store(s[i], std::memory_order_relaxed);
        } else {
            for (i32 i = len; i-- > 0;)
                std::atomic_ref(d[i]).store(s[i], std::memory_order_relaxed);
        }
        return 0;
    }
    std::memmove(dst->Data() + (usize(dp) << shift), src->Data() + (usize(sp) << shift), usize(len) << shift);
    return 0;
}

void SetStatic(VmThread& t, std::string_view field, Object* value) {
    Vm& vm = V(t);
    JField* f = vm.FindField(vm.U().Lookup("java/lang/System"), field);
    *reinterpret_cast<Object**>(vm.StaticAddress(f)) = value;
}

u64 SetIn0(VmThread& t, const u64* a) { return SetStatic(t, "in", ArgRef(a, 0)), 0; }
u64 SetOut0(VmThread& t, const u64* a) { return SetStatic(t, "out", ArgRef(a, 0)), 0; }
u64 SetErr0(VmThread& t, const u64* a) { return SetStatic(t, "err", ArgRef(a, 0)), 0; }

u64 MapLibraryName(VmThread& t, const u64* a) { return Ret(Str(t, Utf8(t, ArgRef(a, 0)) + ".dll")); }

// java.lang.Runtime

u64 AvailableProcessors(VmThread&, const u64*) { return RetInt(i32(std::max(1u, std::thread::hardware_concurrency()))); }
u64 FreeMemory(VmThread& t, const u64*) {
    Heap& h = V(t).GetHeap();
    return RetLong(i64(h.Committed() > h.Used() ? h.Committed() - h.Used() : 0));
}
u64 TotalMemory(VmThread& t, const u64*) { return RetLong(i64(V(t).GetHeap().Committed())); }
u64 MaxMemory(VmThread&, const u64*) { return RetLong(i64(4) << 30); }
u64 Gc(VmThread& t, const u64*) { return V(t).GetHeap().Collect(), 0; }

// java.lang.Thread

u64 CurrentThreadFn(VmThread& t, const u64*) { return Ret(t.javaThread); }
u64 SetCurrentThread(VmThread& t, const u64* a) { return t.javaThread = ArgRef(a, 1), 0; }
u64 Yield0(VmThread& t, const u64*) { return V(t).YieldLock(t), 0; }

u64 SleepNanos0(VmThread& t, const u64* a) {
    i64 nanos = ArgLong(a, 0);
    if (nanos > 0 && !t.interrupted) {
        auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(nanos);
        t.blockedOn = &t.sleepCv;
        V(t).SetThreadStatus(t.javaThread, ThreadStatus::Sleeping);
        t.sleepCv.wait_until(V(t).Lock(), until, [&] { return t.interrupted.load(); });
        V(t).SetThreadStatus(t.javaThread, ThreadStatus::Runnable);
        t.blockedOn = nullptr;
    }
    if (t.interrupted) {
        V(t).ClearInterrupt(t);
        return Throw(t, "java/lang/InterruptedException", "sleep interrupted");
    }
    return 0;
}

u64 Start0(VmThread& t, const u64* a) { return V(t).StartThread(t, ArgRef(a, 0)), 0; }

u64 HoldsLock(VmThread& t, const u64* a) {
    Object* o = ArgRef(a, 0);
    if (!o)
        return Throw(t, "java/lang/NullPointerException");
    return V(t).HoldsLock(t, o);
}

u64 Interrupt0(VmThread& t, const u64* a) {
    Object* jt = ArgRef(a, 0);
    auto* vt = reinterpret_cast<VmThread*>(jt->At<i64>(Off(t, "java/lang/Thread", "eetop")));
    if (vt)
        V(t).Interrupt(*vt);
    return 0;
}

i64 g_nextThreadId = 1 << 16;
u64 NextThreadIdOffset(VmThread&, const u64*) { return RetLong(i64(reinterpret_cast<intptr_t>(&g_nextThreadId))); }

// Thread.dumpThreads: the calling thread's own stack; other threads' stacks are not walked, so theirs are empty.
u64 DumpThreads(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    auto* threads = static_cast<Array*>(ArgRef(a, 0));
    RClass* steArray = vm.ArrayClass(vm.Class("java/lang/StackTraceElement"));
    RootScope roots(t);
    roots(threads);
    auto* out = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(steArray), threads->length)));
    if (!out)
        return 0;
    for (i32 i = 0; i < threads->length; ++i) {
        Object* trace;
        if (threads->Elements<Object*>()[i] == t.javaThread) {
            RClass* throwable = vm.Class("java/lang/Throwable");
            Object* e = roots(vm.New(t, throwable));
            if (!e)
                return 0;
            vm.Call(t, vm.Method("java/lang/Throwable", "<init>", "()V"), {Ret(e)});
            if (t.exception)
                return 0;
            trace = reinterpret_cast<Object*>(vm.Call(
                t, vm.Method("java/lang/Throwable", "getStackTrace", "()[Ljava/lang/StackTraceElement;"), {Ret(e)}));
        } else {
            trace = vm.NewArray(t, steArray, 0);
        }
        if (t.exception)
            return 0;
        out->Elements<Object*>()[i] = trace;
    }
    return Ret(out);
}

u64 GetThreads(VmThread& t, const u64*) {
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

// java.lang.Throwable / StackTraceElement

u64 FillInStackTrace(VmThread& t, const u64* a) {
    V(t).Native().FillInStackTrace(t, ArgRef(a, 0));
    return a[0];
}

JMethod* MethodById(Vm& vm, u32 id) {
    static std::vector<JMethod*> methods;
    if (id >= methods.size() || !methods[id]) {
        methods.assign(vm.U().MethodCount() + 1, nullptr);
        for (JClass* c : vm.U().Classes())
            for (JMethod& m : c->methods)
                if (m.id < methods.size())
                    methods[m.id] = &m;
    }
    return id < methods.size() ? methods[id] : nullptr;
}

// The helpful message of an exception the VM raised, from the bytecode of its innermost frame.
u64 ExtendedNpeMessage(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* self = ArgRef(a, 0);
    auto* trace = self->At<Array*>(Off(t, "java/lang/Throwable", "backtrace"));
    if (!trace || !trace->klass->isArray || trace->klass->elemType != BasicType::Long || trace->length == 0)
        return 0;
    i64 top = trace->Elements<i64>()[0];
    JMethod* m = MethodById(vm, u32(top >> 32));
    if (!m || m->IsNative())
        return 0;
    std::optional<std::string> message = NpeMessage(vm.Sym(), m, u32(top));
    return message ? Ret(Str(t, *message)) : 0;
}

u32 LineOf(JMethod* m, u32 bci) {
    if (!m->info || !m->info->code)
        return 0;
    u32 line = 0, best = 0;
    for (const LineNumber& ln : m->info->code->lines)
        if (ln.pc <= bci && ln.pc >= best) {
            best = ln.pc;
            line = ln.line;
        }
    return line;
}

void InitElement(VmThread& t, Object* e, JMethod* m, u32 bci) {
    Vm& vm = V(t);
    RootScope roots(t);
    roots(e);
    std::string cls(vm.Sym().Str(m->owner->name));
    std::replace(cls.begin(), cls.end(), '/', '.');
    Object* declaring = roots(Str(t, cls));
    Object* name = roots(Str(t, vm.Sym().Str(m->name)));
    Object* file = nullptr;
    if (m->owner->file && m->owner->file->sourceFile.id)
        file = Str(t, vm.Sym().Str(m->owner->file->sourceFile));
    e->At<Object*>(Off(t, "java/lang/StackTraceElement", "declaringClass")) = declaring;
    e->At<Object*>(Off(t, "java/lang/StackTraceElement", "methodName")) = name;
    e->At<Object*>(Off(t, "java/lang/StackTraceElement", "fileName")) = file;
    e->At<i32>(Off(t, "java/lang/StackTraceElement", "lineNumber")) = m->IsNative() ? -2 : i32(LineOf(m, bci));
    e->At<Object*>(Off(t, "java/lang/StackTraceElement", "declaringClassObject")) =
        vm.Mirror(t, vm.Class(m->owner));
}

u64 InitStackTraceElements(VmThread& t, const u64* a) {
    auto* elements = static_cast<Array*>(ArgRef(a, 0));
    auto* backtrace = static_cast<Array*>(ArgRef(a, 1));
    i32 depth = ArgInt(a, 2);
    if (!backtrace)
        return 0;
    for (i32 i = 0; i < depth && i < backtrace->length && i < elements->length; ++i) {
        i64 e = backtrace->Elements<i64>()[i];
        JMethod* m = MethodById(V(t), u32(e >> 32));
        if (m && elements->Elements<Object*>()[i])
            InitElement(t, elements->Elements<Object*>()[i], m, u32(e));
    }
    return 0;
}

// java.lang.String and number bits

u64 Intern(VmThread& t, const u64* a) { return Ret(V(t).Intern(t, ArgRef(a, 0))); }
u64 IdentityBits(VmThread&, const u64* a) { return a[0]; }
u64 FloatToRawIntBits(VmThread&, const u64* a) { return RetInt(i32(u32(a[0]))); }
u64 IntBitsToFloat(VmThread&, const u64* a) { return u64(u32(a[0])); }

template <f64 (*F)(f64)> u64 Math1(VmThread&, const u64* a) {
    return std::bit_cast<u64>(F(std::bit_cast<f64>(a[0])));
}
template <f64 (*F)(f64, f64)> u64 Math2(VmThread&, const u64* a) {
    return std::bit_cast<u64>(F(std::bit_cast<f64>(a[0]), std::bit_cast<f64>(a[1])));
}
f64 Sin(f64 x) { return std::sin(x); }
f64 Cos(f64 x) { return std::cos(x); }
f64 Tan(f64 x) { return std::tan(x); }
f64 Asin(f64 x) { return std::asin(x); }
f64 Acos(f64 x) { return std::acos(x); }
f64 Atan(f64 x) { return std::atan(x); }
f64 Exp(f64 x) { return std::exp(x); }
f64 Log(f64 x) { return std::log(x); }
f64 Log10(f64 x) { return std::log10(x); }
f64 Sqrt(f64 x) { return std::sqrt(x); }
f64 Cbrt(f64 x) { return std::cbrt(x); }
f64 Sinh(f64 x) { return std::sinh(x); }
f64 Cosh(f64 x) { return std::cosh(x); }
f64 Tanh(f64 x) { return std::tanh(x); }
f64 Expm1(f64 x) { return std::expm1(x); }
f64 Log1p(f64 x) { return std::log1p(x); }
f64 Atan2(f64 y, f64 x) { return std::atan2(y, x); }
f64 Pow(f64 x, f64 y) { return std::pow(x, y); }
f64 Hypot(f64 x, f64 y) { return std::hypot(x, y); }
f64 Remainder(f64 x, f64 y) { return std::remainder(x, y); }

// java.lang.ref

u64 RefersTo0(VmThread& t, const u64* a) {
    return ArgRef(a, 0)->At<Object*>(Off(t, "java/lang/ref/Reference", "referent")) == ArgRef(a, 1);
}
u64 Clear0(VmThread& t, const u64* a) {
    ArgRef(a, 0)->At<Object*>(Off(t, "java/lang/ref/Reference", "referent")) = nullptr;
    return 0;
}
u64 WaitForPendingList(VmThread& t, const u64*) {
    V(t).WaitForPendingReferences();
    return 0;
}
u64 GetAndClearPendingList(VmThread& t, const u64*) {
    Object* head = V(t).PendingReferences();
    V(t).PendingReferences() = nullptr;
    return Ret(head);
}
u64 HasPendingList(VmThread& t, const u64*) { return V(t).PendingReferences() != nullptr; }

// Properties

std::string Env(const char* name, std::string fallback = {}) {
    const char* v = std::getenv(name);
    return v ? v : fallback;
}

std::string CurrentDirectory() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    DWORD n = GetCurrentDirectoryW(MAX_PATH, buf);
    std::u16string w(reinterpret_cast<char16_t*>(buf), n);
    return Utf16ToUtf8(w);
#else
    return ".";
#endif
}

u64 PlatformProperties(VmThread& t, const u64*) {
    std::vector<std::string> p(40);
    std::vector<bool> present(40, false);
    auto set = [&](int i, std::string v) {
        p[i] = std::move(v);
        present[i] = true;
    };
    set(0, "US");
    set(1, "en");
    set(4, "\\");
    set(5, "US");
    set(6, "en");
    std::string tmp = Env("TEMP", "C:\\Windows\\Temp");
    if (!tmp.empty() && tmp.back() != '\\')
        tmp += '\\';
    set(17, tmp);
    set(18, "\r\n");
    set(19, "Cp1252");
    set(20, "amd64");
    set(21, "Windows 11");
    set(22, "10.0");
    set(23, ";");
    set(30, "");
    set(31, "64");
    set(32, "little");
    set(33, "amd64");
    set(34, "UnicodeLittle");
    set(35, "Cp1252");
    set(36, "");
    set(37, CurrentDirectory());
    set(38, Env("USERPROFILE", "C:\\"));
    set(39, Env("USERNAME", "user"));
    return Ret(StringArray(t, p, &present));
}

u64 VmProperties(VmThread& t, const u64*) {
    Vm& vm = V(t);
    std::string cp;
    for (const std::string& e : vm.ClassPathEntries()) {
        if (!cp.empty())
            cp += ';';
        cp += e;
    }
    std::string home = vm.U().Lookup("java/lang/Object") ? Env("RIFT_JAVA_HOME", "C:\\Program Files\\Java\\27") : "";
    // An executable carries its own copy of the class library's files.
    for (const auto& [k, v] : vm.Properties())
        if (k == "java.home")
            home = v;
    std::vector<std::string> kv = {
        "java.home", home,
        "java.vm.specification.name", "Java Virtual Machine Specification",
        "java.vm.specification.vendor", "Oracle Corporation",
        "java.vm.specification.version", "27",
        "java.vm.name", "Rift",
        "java.vm.vendor", "Rift",
        "java.vm.version", "0.1.0",
        "java.vm.info", "interpreted mode",
        "jdk.debug", "release",
        "java.class.path", cp,
        "sun.boot.library.path", home + "\\bin",
        "java.library.path", home + "\\bin;.",
        "sun.java.launcher", "SUN_STANDARD",
        "sun.management.compiler", "Rift",
        "java.vm.compressedOopsMode", "64-bit",
        "file.encoding", "UTF-8",
        "native.encoding", "Cp1252",
        "sun.nio.MaxDirectMemorySize", "-1",
        "jdk.module.illegal.native.access", "allow",
        "jdk.reflect.useNativeAccessorOnly", "true",
        // Rift has no AWT toolkit; windows come from native libraries such as LWJGL.
        "java.awt.headless", "true",
    };
    for (const auto& [k, v] : vm.Properties()) {
        if (k == "java.home")
            continue;
        kv.push_back(k);
        kv.push_back(v);
    }
    return Ret(StringArray(t, kv));
}

u64 GetRuntimeArguments(VmThread& t, const u64*) { return Ret(StringArray(t, {})); }
u64 GetNanoTimeAdjustment(VmThread&, const u64* a) {
    using namespace std::chrono;
    i64 offset = ArgLong(a, 0);
    i64 now = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    i64 adj = now - offset * 1000000000LL;
    if (adj > (i64(1) << 62) || adj < -(i64(1) << 62))
        return RetLong(-1);
    return RetLong(adj);
}
u64 LatestUserDefinedLoader(VmThread& t, const u64*) { return Ret(V(t).SystemLoader()); }

// jdk.internal.misc.Signal

u64 FindSignal0(VmThread& t, const u64* a) {
    std::string n = Utf8(t, ArgRef(a, 0));
    if (n == "INT")
        return RetInt(2);
    if (n == "TERM")
        return RetInt(15);
    if (n == "BREAK")
        return RetInt(21);
    if (n == "ABRT")
        return RetInt(22);
    return RetInt(-1);
}
u64 Handle0(VmThread&, const u64*) { return RetLong(0); }

// jdk.internal.reflect.Reflection

u64 GetCallerClass(VmThread& t, const u64*) {
    Vm& vm = V(t);
    auto frames = VirtualFrames(t.top);
    for (usize i = 1; i < frames.size(); ++i) {
        JMethod* m = frames[i].first;
        std::string_view owner = vm.Sym().Str(m->owner->name), name = vm.Sym().Str(m->name);
        if ((owner == "java/lang/reflect/Method" && name == "invoke") || owner.starts_with("jdk/internal/reflect/"))
            continue;
        return Ret(vm.Mirror(t, vm.Class(m->owner)));
    }
    return 0;
}

u64 GetClassContext(VmThread& t, const u64*) {
    Vm& vm = V(t);
    std::vector<RClass*> classes;
    for (auto [m, bci] : VirtualFrames(t.top)) {
        std::string_view owner = vm.Sym().Str(m->owner->name);
        if (owner.starts_with("jdk/internal/reflect/") ||
            (owner == "java/lang/reflect/Method" && vm.Sym().Str(m->name) == "invoke"))
            continue;
        classes.push_back(vm.Class(m->owner));
    }
    RootScope roots(t);
    auto* a = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(vm.wk.klass), i32(classes.size()))));
    for (usize i = 0; a && i < classes.size(); ++i)
        a->Elements<Object*>()[i] = vm.Mirror(t, classes[i]);
    return Ret(a);
}

// StackWalker.getCallerClass: the caller of the method that called getCallerClass.
u64 WalkerCallerClass(VmThread& t, const u64*) {
    Vm& vm = V(t);
    int depth = 0;
    for (auto [m, bci] : VirtualFrames(t.top)) {
        std::string_view owner = vm.Sym().Str(m->owner->name);
        if (owner.starts_with("jdk/internal/reflect/") ||
            (owner == "java/lang/reflect/Method" && vm.Sym().Str(m->name) == "invoke"))
            continue;
        if (depth++ == 1)
            return Ret(vm.Mirror(t, vm.Class(m->owner)));
    }
    return Throw(t, "java/lang/IllegalCallerException", "no caller frame");
}

u64 GetClassAccessFlags(VmThread& t, const u64* a) {
    RClass* c = V(t).FromMirror(ArgRef(a, 0));
    return RetInt(c ? c->jc->access : 0);
}

u64 AreNestMates(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    RClass* x = vm.FromMirror(ArgRef(a, 0));
    RClass* y = vm.FromMirror(ArgRef(a, 1));
    auto host = [&](RClass* c) {
        Symbol h = c->jc->file ? c->jc->file->nestHost : Symbol{};
        return h.id ? h : c->jc->name;
    };
    return x && y && host(x) == host(y);
}

u64 Get0(VmThread& t, const u64* a) {
    return Ret(ArgRef(a, 0)->At<Object*>(Off(t, "java/lang/ref/Reference", "referent")));
}

u64 InitStackTraceElement(VmThread& t, const u64* a) {
    Object* sfi = ArgRef(a, 1);
    (void)sfi;
    (void)a;
    (void)t;
    return 0;
}

u64 PerfCreateLong(VmThread& t, const u64*) {
    Vm& vm = V(t);
    return vm.Call(t, vm.Method("java/nio/ByteBuffer", "allocate", "(I)Ljava/nio/ByteBuffer;"), {8});
}

u64 PerfCreateByteArray(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    i32 len = ArgInt(a, 5);
    return vm.Call(t, vm.Method("java/nio/ByteBuffer", "allocate", "(I)Ljava/nio/ByteBuffer;"), {RetInt(len)});
}

u64 HighResCounter(VmThread& t, const u64* a) { return NanoTime(t, a); }
u64 HighResFrequency(VmThread&, const u64*) { return RetLong(1000000000); }
u64 Win32SetErrorMode(VmThread&, const u64* a) {
#ifdef _WIN32
    return RetLong(i64(::SetErrorMode(UINT(a[0]))));
#else
    return 0;
#endif
}
u64 IovMax(VmThread&, const u64*) { return RetInt(16); }
u64 WritevMax(VmThread&, const u64*) { return RetLong(INT32_MAX); }
u64 FdVal(VmThread& t, const u64* a) { return RetInt(ArgRef(a, 0)->At<i32>(Off(t, "java/io/FileDescriptor", "fd"))); }
u64 CleanupClose0(VmThread&, const u64* a) {
#ifdef _WIN32
    HANDLE h = reinterpret_cast<HANDLE>(a[1]);
    if (h && h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
#endif
    return 0;
}

u64 Halt0(VmThread& t, const u64* a) {
    V(t).Exit(ArgInt(a, 0));
    return 0;
}

} // namespace

void RegisterLangNatives(Natives& n) {
    n.Register("java/lang/Object", "getClass", "()Ljava/lang/Class;", GetClass);
    n.Register("java/lang/Object", "hashCode", "()I", HashCode);
    n.Register("java/lang/Object", "clone", "()Ljava/lang/Object;", Clone);
    n.Register("java/lang/Object", "notify", "()V", Notify);
    n.Register("java/lang/Object", "notifyAll", "()V", NotifyAll);
    n.Register("java/lang/Object", "wait0", "(J)V", Wait0);

    n.Register("java/lang/System", "registerNatives", "()V", Noop);
    n.Register("java/lang/System", "currentTimeMillis", "()J", CurrentTimeMillis);
    n.Register("java/lang/System", "nanoTime", "()J", NanoTime);
    n.Register("java/lang/System", "arraycopy", "(Ljava/lang/Object;ILjava/lang/Object;II)V", ArrayCopy);
    n.Register("java/lang/System", "identityHashCode", "(Ljava/lang/Object;)I", IdentityHashCode);
    n.Register("java/lang/System", "setIn0", "(Ljava/io/InputStream;)V", SetIn0);
    n.Register("java/lang/System", "setOut0", "(Ljava/io/PrintStream;)V", SetOut0);
    n.Register("java/lang/System", "setErr0", "(Ljava/io/PrintStream;)V", SetErr0);
    n.Register("java/lang/System", "mapLibraryName", "(Ljava/lang/String;)Ljava/lang/String;", MapLibraryName);

    n.Register("java/lang/Runtime", "availableProcessors", "()I", AvailableProcessors);
    n.Register("java/lang/Runtime", "freeMemory", "()J", FreeMemory);
    n.Register("java/lang/Runtime", "totalMemory", "()J", TotalMemory);
    n.Register("java/lang/Runtime", "maxMemory", "()J", MaxMemory);
    n.Register("java/lang/Runtime", "gc", "()V", Gc);
    n.Register("java/lang/Shutdown", "halt0", "(I)V", Halt0);
    n.Register("java/lang/Shutdown", "beforeHalt", "()V", Noop);

    n.Register("java/lang/Thread", "registerNatives", "()V", Noop);
    n.Register("java/lang/Thread", "currentThread", "()Ljava/lang/Thread;", CurrentThreadFn);
    n.Register("java/lang/Thread", "currentCarrierThread", "()Ljava/lang/Thread;", CurrentThreadFn);
    n.Register("java/lang/Thread", "setCurrentThread", "(Ljava/lang/Thread;)V", SetCurrentThread);
    n.Register("java/lang/Thread", "scopedValueCache", "()[Ljava/lang/Object;", Null);
    n.Register("java/lang/Thread", "setScopedValueCache", "([Ljava/lang/Object;)V", Noop);
    n.Register("java/lang/Thread", "findScopedValueBindings", "()Ljava/lang/Object;", Null);
    n.Register("java/lang/Thread", "ensureMaterializedForStackWalk", "(Ljava/lang/Object;)V", Noop);
    n.Register("java/lang/Thread", "yield0", "()V", Yield0);
    n.Register("java/lang/Thread", "sleepNanos0", "(J)V", SleepNanos0);
    n.Register("java/lang/Thread", "start0", "()V", Start0);
    n.Register("java/lang/Thread", "holdsLock", "(Ljava/lang/Object;)Z", HoldsLock);
    n.Register("java/lang/Thread", "interrupt0", "()V", Interrupt0);
    n.Register("java/lang/Thread", "clearInterruptEvent", "()V", Noop);
    n.Register("java/lang/Thread", "setPriority0", "(I)V", Noop);
    n.Register("java/lang/Thread", "setNativeName", "(Ljava/lang/String;)V", Noop);
    n.Register("java/lang/Thread", "getNextThreadIdOffset", "()J", NextThreadIdOffset);
    n.Register("java/lang/Thread", "getThreads", "()[Ljava/lang/Thread;", GetThreads);
    n.Register("java/lang/Thread", "dumpThreads", "([Ljava/lang/Thread;)[[Ljava/lang/StackTraceElement;", DumpThreads);

    n.Register("java/lang/Throwable", "fillInStackTrace", "(I)Ljava/lang/Throwable;", FillInStackTrace);
    n.Register("java/lang/StackTraceElement", "initStackTraceElements",
               "([Ljava/lang/StackTraceElement;Ljava/lang/Object;I)V", InitStackTraceElements);

    n.Register("java/lang/String", "intern", "()Ljava/lang/String;", Intern);
    n.Register("java/lang/StringUTF16", "isBigEndian", "()Z", False);
    n.Register("java/lang/Float", "floatToRawIntBits", "(F)I", FloatToRawIntBits);
    n.Register("java/lang/Float", "intBitsToFloat", "(I)F", IntBitsToFloat);
    n.Register("java/lang/Double", "doubleToRawLongBits", "(D)J", IdentityBits);
    n.Register("java/lang/Double", "longBitsToDouble", "(J)D", IdentityBits);

    n.Register("java/lang/StrictMath", "sin", "(D)D", Math1<Sin>);
    n.Register("java/lang/StrictMath", "cos", "(D)D", Math1<Cos>);
    n.Register("java/lang/StrictMath", "tan", "(D)D", Math1<Tan>);
    n.Register("java/lang/StrictMath", "asin", "(D)D", Math1<Asin>);
    n.Register("java/lang/StrictMath", "acos", "(D)D", Math1<Acos>);
    n.Register("java/lang/StrictMath", "atan", "(D)D", Math1<Atan>);
    n.Register("java/lang/StrictMath", "exp", "(D)D", Math1<Exp>);
    n.Register("java/lang/StrictMath", "log", "(D)D", Math1<Log>);
    n.Register("java/lang/StrictMath", "log10", "(D)D", Math1<Log10>);
    n.Register("java/lang/StrictMath", "sqrt", "(D)D", Math1<Sqrt>);
    n.Register("java/lang/StrictMath", "cbrt", "(D)D", Math1<Cbrt>);
    n.Register("java/lang/StrictMath", "sinh", "(D)D", Math1<Sinh>);
    n.Register("java/lang/StrictMath", "cosh", "(D)D", Math1<Cosh>);
    n.Register("java/lang/StrictMath", "tanh", "(D)D", Math1<Tanh>);
    n.Register("java/lang/StrictMath", "expm1", "(D)D", Math1<Expm1>);
    n.Register("java/lang/StrictMath", "log1p", "(D)D", Math1<Log1p>);
    n.Register("java/lang/StrictMath", "atan2", "(DD)D", Math2<Atan2>);
    n.Register("java/lang/StrictMath", "pow", "(DD)D", Math2<Pow>);
    n.Register("java/lang/StrictMath", "hypot", "(DD)D", Math2<Hypot>);
    n.Register("java/lang/StrictMath", "IEEEremainder", "(DD)D", Math2<Remainder>);

    n.Register("java/lang/ref/Reference", "refersTo0", "(Ljava/lang/Object;)Z", RefersTo0);
    n.Register("java/lang/ref/PhantomReference", "refersTo0", "(Ljava/lang/Object;)Z", RefersTo0);
    n.Register("java/lang/ref/Reference", "clear0", "()V", Clear0);
    n.Register("java/lang/ref/PhantomReference", "clear0", "()V", Clear0);
    n.Register("java/lang/ref/Reference", "getAndClearReferencePendingList", "()Ljava/lang/ref/Reference;", GetAndClearPendingList);
    n.Register("java/lang/ref/Reference", "hasReferencePendingList", "()Z", HasPendingList);
    n.Register("java/lang/ref/Reference", "waitForReferencePendingList", "()V", WaitForPendingList);
    n.Register("java/lang/ref/Finalizer", "isFinalizationEnabled", "()Z", False);

    for (NativeFn fn : {NativeFn(GetClass), NativeFn(HashCode), NativeFn(IdentityHashCode), NativeFn(CurrentTimeMillis), NativeFn(NanoTime),
                        NativeFn(ArrayCopy), NativeFn(CurrentThreadFn), NativeFn(Noop), NativeFn(False), NativeFn(Null),
                        NativeFn(FloatToRawIntBits), NativeFn(IntBitsToFloat), NativeFn(IdentityBits),
                        NativeFn(AvailableProcessors), NativeFn(Math1<Sin>), NativeFn(Math1<Cos>), NativeFn(Math1<Tan>),
                        NativeFn(Math1<Asin>), NativeFn(Math1<Acos>), NativeFn(Math1<Atan>), NativeFn(Math1<Exp>),
                        NativeFn(Math1<Log>), NativeFn(Math1<Log10>), NativeFn(Math1<Sqrt>), NativeFn(Math1<Cbrt>),
                        NativeFn(Math1<Sinh>), NativeFn(Math1<Cosh>), NativeFn(Math1<Tanh>), NativeFn(Math1<Expm1>),
                        NativeFn(Math1<Log1p>), NativeFn(Math2<Atan2>), NativeFn(Math2<Pow>), NativeFn(Math2<Hypot>),
                        NativeFn(Math2<Remainder>)})
        n.Leaf(fn);
    n.Register("jdk/internal/util/SystemProps$Raw", "platformProperties", "()[Ljava/lang/String;", PlatformProperties);
    n.Register("jdk/internal/util/SystemProps$Raw", "vmProperties", "()[Ljava/lang/String;", VmProperties);
    n.Register("jdk/internal/misc/VM", "initialize", "()V", Noop);
    n.Register("jdk/internal/misc/VM", "initializeFromArchive", "(Ljava/lang/Class;)V", Noop);
    n.Register("jdk/internal/misc/VM", "getRuntimeArguments", "()[Ljava/lang/String;", GetRuntimeArguments);
    n.Register("jdk/internal/misc/VM", "getNanoTimeAdjustment", "(J)J", GetNanoTimeAdjustment);
    n.Register("jdk/internal/misc/VM", "latestUserDefinedLoader0", "()Ljava/lang/ClassLoader;", LatestUserDefinedLoader);
    n.Register("jdk/internal/misc/VM", "getuid", "()J", Null);
    n.Register("jdk/internal/misc/VM", "geteuid", "()J", Null);
    n.Register("jdk/internal/misc/VM", "getgid", "()J", Null);
    n.Register("jdk/internal/misc/VM", "getegid", "()J", Null);
    n.Register("jdk/internal/misc/CDS", "getCDSConfigStatus", "()I", CdsConfigStatus);
    // sun.misc.Unsafe memory-access warnings walk the stack on first use; Rift prints no such warnings.
    n.Register("sun/misc/Unsafe", "beforeMemoryAccess", "()V", Null);
    n.Register("jdk/internal/misc/CDS", "initializeFromArchive", "(Ljava/lang/Class;)V", InitializeFromArchive);
    n.Register("jdk/internal/misc/CDS", "defineArchivedModules", "(Ljava/lang/ClassLoader;Ljava/lang/ClassLoader;)V",
               DefineArchivedModules);
    n.Register("jdk/internal/misc/CDS", "getRandomSeedForDumping", "()J", RandomSeedForDumping);
    n.Register("jdk/internal/misc/CDS", "logLambdaFormInvoker", "(Ljava/lang/String;)V", Noop);
    n.Register("jdk/internal/misc/Signal", "findSignal0", "(Ljava/lang/String;)I", FindSignal0);
    n.Register("jdk/internal/misc/Signal", "handle0", "(IJ)J", Handle0);
    n.Register("jdk/internal/misc/Signal", "raise0", "(I)V", Noop);

    n.Register("java/lang/ref/Reference", "get0", "()Ljava/lang/Object;", Get0);
    n.Register("java/lang/ref/Finalizer", "reportComplete", "(Ljava/lang/Object;)V", Noop);
    n.Register("java/lang/StackTraceElement", "initStackTraceElement", "", InitStackTraceElement);
    n.Register("java/lang/NullPointerException", "getExtendedNPEMessage", "()Ljava/lang/String;", ExtendedNpeMessage);
    n.Register("jdk/internal/misc/CDS", "needsClassInitBarrier0", "(Ljava/lang/Class;)Z", False);
    n.Register("jdk/internal/misc/CDS", "isDumpingClassList0", "()Z", False);
    n.Register("jdk/internal/misc/CDS", "isDumpingArchive0", "()Z", False);
    n.Register("jdk/internal/misc/CDS", "isSharingEnabled0", "()Z", False);
    n.Register("jdk/internal/perf/Perf", "registerNatives", "()V", Noop);
    n.Register("jdk/internal/perf/Perf", "createLong", "", PerfCreateLong);
    n.Register("jdk/internal/perf/Perf", "createByteArray", "", PerfCreateByteArray);
    n.Register("jdk/internal/perf/Perf", "highResCounter", "()J", HighResCounter);
    n.Register("jdk/internal/perf/Perf", "highResFrequency", "()J", HighResFrequency);
    n.Register("jdk/internal/vm/ContinuationSupport", "isSupported0", "()Z", False);
    n.Register("jdk/internal/vm/Continuation", "pin", "()V", Noop);
    n.Register("jdk/internal/vm/Continuation", "unpin", "()V", Noop);
    n.Register("jdk/internal/vm/Continuation", "registerNatives", "()V", Noop);
    n.Register("sun/io/Win32ErrorMode", "setErrorMode", "(J)J", Win32SetErrorMode);
    n.Register("sun/nio/ch/IOUtil", "iovMax", "()I", IovMax);
    n.Register("sun/nio/ch/IOUtil", "writevMax", "()J", WritevMax);
    n.Register("sun/nio/ch/IOUtil", "initIDs", "()V", Noop);
    n.Register("sun/nio/ch/IOUtil", "fdVal", "(Ljava/io/FileDescriptor;)I", FdVal);
    n.Register("java/io/FileCleanable", "cleanupClose0", "(IJ)V", CleanupClose0);
    n.Register("java/lang/SecurityManager", "getClassContext", "()[Ljava/lang/Class;", GetClassContext);
    n.Register("java/lang/StackWalker", "getCallerClass", "()Ljava/lang/Class;", WalkerCallerClass);
    n.Register("jdk/internal/reflect/Reflection", "getCallerClass", "()Ljava/lang/Class;", GetCallerClass);
    n.Register("jdk/internal/reflect/Reflection", "getClassAccessFlags", "(Ljava/lang/Class;)I", GetClassAccessFlags);
    n.Register("jdk/internal/reflect/Reflection", "areNestMates", "(Ljava/lang/Class;Ljava/lang/Class;)Z", AreNestMates);
}

} // namespace Rift::Runtime
