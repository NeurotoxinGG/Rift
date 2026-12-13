#pragma once

#include "Rift/Runtime/Object.h"
#include "Rift/Universe/Universe.h"

#include <atomic>
#include <immintrin.h>
#include <intrin.h>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <span>
#include <vector>

namespace Rift {
class ClassPath;
}

namespace Rift::Runtime {

// Ends the process once Java shutdown has run, skipping the teardown of the VM's heaps and tables.
[[noreturn]] void ExitProcessNow(int code);

class Vm;
class Interpreter;
class Natives;
class Heap;
class HeapArchive;
struct MethodCode;
struct FrameInfo;
struct VmThread;

enum class InitState : u8 { Linked, Initializing, Initialized, Erroneous };
// What kind of java.lang.ref.Reference a class is. The collector treats the referent of Weak and Phantom references
// as weak; Soft and Final ones keep it alive.
enum class RefKind : u8 { None, Soft, Weak, Phantom, Final };

struct RClass {
    JClass* jc = nullptr;
    RClass* super = nullptr;
    RClass* component = nullptr;
    u32 instanceSize = 0;
    u32 fieldEnd = 0; // where a subclass's fields may start: instanceSize without the padding
    u32 elemShift = 0;
    BasicType elemType = BasicType::Object;
    bool isArray = false;
    bool isPrimitive = false;
    RefKind refKind = RefKind::None;
    InitState init = InitState::Linked;
    VmThread* initThread = nullptr;
    u8* statics = nullptr;
    std::span<const u32> refOffsets;
    std::span<const u32> staticRefOffsets;
    Object* mirror = nullptr;
    // Subtype checks: display[d] is the superclass at depth d (Object is at 0) for depths below DisplayDepth, so a
    // class target needs one compare; lastSuper caches the last interface, array or deep class found a supertype.
    static constexpr u32 DisplayDepth = 8;
    u32 depth = 0;
    RClass* display[DisplayDepth] = {};
    RClass* lastSuper = nullptr;
    // Interface tests: an interface owns bit ifaceIndex, kept as the word at ifaceWord and the mask ifaceMask; a
    // class sets the bits of every interface it implements. Compiled code reads the target's word and mask, so the
    // numbering, which follows load order, never enters an image.
    u32 ifaceIndex = ~0u;
    u32 ifaceWord = 0;
    u64 ifaceMask = 0;
    u32 ifaceWords = 0;
    u64* ifaceBits = nullptr;
    // Virtual dispatch. vtable[slot] is what a call of the slot's method runs on this class; slots belong to the
    // public and protected methods classes declare. itable holds, for each interface a call reached this class
    // through, what each of the interface's methods runs here, up to a null interface. Compiled code reads both.
    // Compiled code calls through vcalls and calls, which hold the call slot of each method instead of the method.
    struct ItableEntry {
        RClass* iface;
        JMethod** methods;
        void* const* calls;
    };
    JMethod** vtableData = nullptr;
    u32 vtableSize = 0;
    void* const* vcalls = nullptr;
    ItableEntry* itable = nullptr;
    // What a running VM builds and caches as it links classes; a linked executable's classes have none.
    struct Dynamic {
        std::vector<u32> refOffsets;
        std::vector<u32> staticRefOffsets;
        std::unordered_map<const JMethod*, JMethod*> dispatch;
        std::unordered_map<const RClass*, bool> assignable;
        std::vector<JMethod*> vtable;
        std::vector<void*> vcalls;
        std::vector<ItableEntry> itableStore;
        std::vector<std::vector<JMethod*>> itableMethods;
        std::vector<std::vector<void*>> itableCalls;
        std::vector<JMethod*> imethods; // an interface's methods, in itable order
    };
    Dynamic* dyn = nullptr;

    std::string_view Name() const;
};

struct Frame {
    Frame* parent;
    const FrameInfo* code;
    u64* slots;
    u32 pc;
};

// The bytecode index a frame is at: compiled frames find their call by its return address on the stack.
u32 FrameBci(const Frame* f);
// The site a frame is suspended at.
u32 FrameSite(const Frame* f);
// The frames of methods a compiled frame inlined, innermost first, then the frame's own method: method and bci.
void ForEachVirtualFrame(const Frame* f, const std::function<void(JMethod*, u32)>& fn);
// The thread's frames as the program sees them, inlined ones included, innermost first.
std::vector<std::pair<JMethod*, u32>> VirtualFrames(const Frame* top);

// The interpreter's slot stack. Its pages are committed up front but zero-filled by the OS on first touch, so a
// thread only costs the memory its deepest call chain used.
class SlotStack {
public:
    SlotStack() = default;
    ~SlotStack();
    SlotStack(const SlotStack&) = delete;
    SlotStack& operator=(const SlotStack&) = delete;
    void resize(usize slots);
    u64* data() const { return m_data; }
    usize size() const { return m_size; }

private:
    u64* m_data = nullptr;
    usize m_size = 0;
};

// A thread's allocation buffer: top, end, the heap base and the start bitmap, which compiled code reads at offsets
// 0, 8, 16 and 24. Memory between top and end is zeroed and owned by the thread.
struct Tlab {
    u8* top = nullptr;
    u8* end = nullptr;
    u8* base = nullptr;
    u64* starts = nullptr;
};

struct VmThread {
    Vm* vm = nullptr;
    Tlab tlab;
    Object* javaThread = nullptr;
    Object* exception = nullptr;
    Object* caught = nullptr; // taken by a handler, read by its ExceptionObject
    Frame* top = nullptr;
    std::vector<Object*> roots;
    SlotStack stack;
    usize sp = 0;
    bool daemon = false;
    std::atomic<bool> interrupted{false};
    void* jniEnv = nullptr;
    // JNI local references of the native frames on this thread, and the marks of their local frames.
    std::vector<Object*> jniLocals;
    std::vector<usize> jniFrames;
    bool inNative = false;
    u32 nativeDepth = 0;
    bool parkPermit = false;
    std::condition_variable_any parkCv;
    std::condition_variable_any sleepCv;
    // The condition the thread is blocked on, which an interrupt signals, and the mutex it waits with (the VM lock
    // when null).
    std::atomic<std::condition_variable_any*> blockedOn{nullptr};
    std::mutex* blockedMu = nullptr;
    // What the thread runs: Java code, which reaches safepoint polls, VM code under the VM lock, or neither, being
    // blocked or not started, with its registers captured. Only threads in Java code stop for a collection.
    std::atomic<u32> state{0};
    u32 index = 0; // names the thread in lock words, from 1
    u32 osId = 0;  // the operating system's id of the thread, for the management beans
    std::atomic<u64> allocated{0}; // bytes in the allocation buffers it has filled, for the management beans
    // Native state captured when the thread stops running Java or VM code, scanned conservatively by the collector.
    u64 savedRegs[32] = {};
    u64 savedRsp = 0;
    u64 stackHigh = 0;
    // Compiled code throws StackOverflowError when its frame would sit below this address.
    u64 stackLimit = 0;
};

// While a native method runs, a frame record of it heads its thread's frames, so stack traces and walks show it
// as HotSpot does, at "Native Method". Natives that ask for their caller skip it (see CallerFrames).
const FrameInfo* NativeFrameInfo(JMethod* m);
struct NativeFrame {
    Frame frame;
    VmThread& t;
    NativeFrame(VmThread& thread, JMethod* m) : frame{thread.top, NativeFrameInfo(m), nullptr, 0}, t(thread) {
        t.top = &frame;
    }
    ~NativeFrame() { t.top = frame.parent; }
    NativeFrame(const NativeFrame&) = delete;
    NativeFrame& operator=(const NativeFrame&) = delete;
};

// Keeps objects referenced from C++ locals alive across allocations.
class RootScope {
public:
    explicit RootScope(VmThread& t) : m_t(t), m_mark(t.roots.size()) {}
    ~RootScope() { m_t.roots.resize(m_mark); }
    template <typename T> T* operator()(T* o) {
        m_t.roots.push_back(o);
        return o;
    }

private:
    VmThread& m_t;
    usize m_mark;
};

void CaptureCurrentThread();
// Prints the faulting address and a symbolized stack when the process crashes.
void InstallCrashFilter();
void CaptureThreadState(VmThread& t);

void WaitForLock(std::atomic<u32>& word, u32 seen);
void WakeLockWaiter(std::atomic<u32>& word);

enum class ThreadState : u32 { Safe, InVm, InJava };

// Thread status words as jdk.internal.misc.VM.toThreadState reads them (JVMTI state bits).
namespace ThreadStatus {
constexpr i32 Runnable = 0x5;
constexpr i32 Terminated = 0x2;
constexpr i32 Sleeping = 0xE1;
constexpr i32 ObjectWait = 0x191;
constexpr i32 TimedObjectWait = 0x1A1;
constexpr i32 Parked = 0x291;
constexpr i32 TimedParked = 0x2A1;
} // namespace ThreadStatus

inline thread_local VmThread* CurrentThread = nullptr;

// The VM lock: held by a thread running VM code (the interpreter, natives, runtime helpers), never while compiled
// Java code runs. Uncontended lock and unlock are one atomic each; waiters spin briefly, then sleep on the lock word.
// Taking and releasing it moves the current thread between VM code and the safe state.
class VmLock {
public:
    void lock() {
        VmThread* t = CurrentThread;
        // Uncontended, the thread goes straight to VM code: no collection runs before it lets go of the lock, so
        // its registers need no capture.
        if (!TryAcquire()) {
            if (t)
                Leave(*t);
            Acquire();
        }
        m_since = __rdtsc();
        if (t)
            t->state.store(u32(ThreadState::InVm), std::memory_order_relaxed);
    }
    void unlock() {
        if (VmThread* t = CurrentThread)
            Leave(*t);
        Release();
    }
    // Releases the lock for t to run compiled Java code, which stops at its safepoint polls.
    void EnterJava(VmThread& t) {
        t.state.store(u32(ThreadState::InJava));
        Release();
    }
    // Someone waits and the holder had the lock for a time slice: interpreted code then lets the waiter in.
    bool Contended() const {
        return m_waiters.load(std::memory_order_relaxed) != 0 && __rdtsc() - m_since > SliceTicks;
    }
    // Lets a waiter in: reacquires once another thread took the lock, or after a short wait.
    void LetIn(VmThread& t) {
        Leave(t);
        Release();
        for (u32 i = 0; i < 4096 && m_waiters.load() != 0 && m_held.load(std::memory_order_relaxed) == 0; ++i)
            Pause();
        Acquire();
        m_since = __rdtsc();
        t.state.store(u32(ThreadState::InVm), std::memory_order_relaxed);
    }

private:
    static void Leave(VmThread& t) {
        CaptureThreadState(t);
        t.state.store(u32(ThreadState::Safe));
    }
    // Unfair: a releasing thread may take the lock straight back, which keeps short VM calls from convoying.
    bool TryAcquire() {
        u32 expected = 0;
        return m_held.load(std::memory_order_relaxed) == 0 && m_held.compare_exchange_strong(expected, 1);
    }
    void Acquire() {
        if (TryAcquire())
            return;
        for (u32 i = 0; i < 256; ++i) {
            Pause();
            if (TryAcquire())
                return;
        }
        m_waiters.fetch_add(1);
        while (m_held.exchange(2) != 0)
            WaitForLock(m_held, 2);
        m_waiters.fetch_sub(1);
    }
    void Release() {
        if (m_held.exchange(0) == 2)
            WakeLockWaiter(m_held);
    }
    static void Pause() {
#if defined(_M_X64) || defined(__x86_64__)
        _mm_pause();
#endif
    }
    static constexpr u64 SliceTicks = u64(1) << 21;
    alignas(64) std::atomic<u32> m_held{0};
    u64 m_since = 0;
    std::atomic<u32> m_waiters{0};
};

// Releases the VM lock while a native blocks.
class Blocking {
public:
    explicit Blocking(VmLock& l) : m_l(l) { m_l.unlock(); }
    ~Blocking() { m_l.lock(); }

private:
    VmLock& m_l;
};

// Runs VM code from Java code: takes the VM lock unless the thread holds it already.
class VmScope {
public:
    explicit VmScope(VmThread& t);
    ~VmScope();

private:
    VmThread& m_t;
    bool m_entered;
};

// Runs compiled Java code from VM code: releases the VM lock while it runs.
class JavaScope {
public:
    explicit JavaScope(VmThread& t);
    ~JavaScope();

private:
    VmThread& m_t;
    bool m_left;
};

// An inflated lock: one a thread waited on, contended for, or that holds the identity hash of a locked object.
struct Monitor {
    std::mutex mu;
    std::condition_variable_any entry;
    std::condition_variable_any waiters;
    std::atomic<VmThread*> owner{nullptr};
    u32 count = 0;
    u32 hash = 0;   // the identity hash the lock word held, 0 when none
    u32 users = 0;  // threads entering or waiting; a monitor in use is never deflated
    u32 index = 0;
    Object* object = nullptr;
};

class Vm {
public:
    Vm(Universe& u, ClassPath& cp, std::vector<std::string> classPath);
    ~Vm();

    int Run(JClass* mainClass, const std::vector<std::string>& args);
    // Boots the VM and runs task on its main thread instead of a program.
    int RunTask(const std::function<int(VmThread&)>& task);
    // Called after boot, before the main class initializes; false aborts the run.
    void SetBootHook(std::function<bool(VmThread&)> hook) { m_bootHook = std::move(hook); }
    // The heap archive an executable carries, restored when the class library first asks for it.
    void SetHeapArchive(std::span<const u8> bytes) { m_heapBytes = bytes; }
    // Boots the class library as for an archive, saves it to path and exits.
    void SetDumpHeap(std::string path) { m_dumpHeap = std::move(path); }
    bool DumpingHeap() const { return !m_dumpHeap.empty(); }
    HeapArchive* Archive(VmThread& t);

    Universe& U() { return m_u; }
    SymbolTable& Sym() { return m_u.Symbols(); }
    Interpreter& Interp() { return *m_interp; }
    Natives& Native() { return *m_natives; }
    Heap& GetHeap() { return *m_heap; }

    RClass* Class(JClass* c);
    RClass* Class(std::string_view name);
    RClass* ArrayClass(RClass* component);
    RClass* PrimitiveClass(BasicType t);
    bool Initialize(VmThread& t, RClass* c);
    bool IsInstance(Object* o, RClass* c);
    bool IsAssignable(RClass* from, RClass* to);
    static constexpr u32 NoSlot = ~0u;
    // The vtable slot of a class method, or the itable index of an interface method; NoSlot otherwise.
    u32 VSlot(const JMethod* m) const { return m->id < m_vslot.size() ? m_vslot[m->id] : NoSlot; }
    u32 ISlot(const JMethod* m) const { return m->id < m_islot.size() ? m_islot[m->id] : NoSlot; }
    // Adds what iface's methods run on k to k's itable.
    void EnsureItable(RClass* k, RClass* iface);
    // Whether subtype checks against to compare one display entry: classes that are neither arrays nor interfaces,
    // and shallow enough.
    static bool UsesDisplay(const RClass* to) {
        return !to->isArray && !to->isPrimitive && to->depth < RClass::DisplayDepth && !to->jc->IsInterface();
    }
    u32 FieldOffset(JField* f);
    u8* StaticAddress(JField* f);
    // Set while code for an image is compiled: classes initialize again when the image runs, so no static value
    // seen now may be built into it.
    bool compilingImage = false;
    JField* FindField(JClass* c, std::string_view name, std::string_view desc = {});
    JMethod* FindMethod(JClass* c, std::string_view name, std::string_view desc);
    JMethod* Dispatch(RClass* receiver, JMethod* resolved);

    Object* New(VmThread& t, RClass* c);
    Array* NewArray(VmThread& t, RClass* arrayClass, i32 length);
    u32 ObjectSize(Object* o) const;
    Object* Clone(VmThread& t, Object* o);

    Object* NewString(VmThread& t, std::u16string_view chars);
    Object* NewStringUtf8(VmThread& t, std::string_view utf8);
    Object* Intern(VmThread& t, Object* s);
    bool IsInterned(Object* s);
    Object* ConstantString(VmThread& t, Symbol s);
    std::u16string StringChars(Object* s);
    std::string StringUtf8(Object* s);
    // The message of a ClassCastException casting an object of class from to class to, as HotSpot words it.
    std::string CastMessage(VmThread& t, RClass* from, RClass* to);

    Object* Mirror(VmThread& t, RClass* c);
    RClass* FromMirror(Object* mirror);
    // Hidden slot of jdk.internal.reflect.ConstantPool holding the RClass whose pool it exposes.
    u32 PoolSlot() const { return m_poolSlot; }

    // Creates and records an exception of the named class; false is returned for convenience.
    bool Throw(VmThread& t, std::string_view className, std::string_view message = {});
    void* Allocate(VmThread& t, usize bytes);
    bool ThrowObject(VmThread& t, Object* e);

    u64 Call(VmThread& t, JMethod* m, std::initializer_list<u64> args);
    u64 Call(VmThread& t, JMethod* m, const u64* args, u32 count);
    JMethod* Method(std::string_view owner, std::string_view name, std::string_view desc);

    u32 IdentityHash(Object* o);

    // Monitors and the global VM lock.
    void MonitorEnter(VmThread& t, Object* o);
    bool MonitorExit(VmThread& t, Object* o);
    bool Wait(VmThread& t, Object* o, i64 millis);
    bool Notify(VmThread& t, Object* o, bool all);
    void Interrupt(VmThread& target);
    // Clears a thread's interrupt, the VM's flag and Thread.interrupted, as a thrown InterruptedException does.
    void ClearInterrupt(VmThread& t);
    // Thread.getState's source, FieldHolder.threadStatus, in JVMTI bits (see ThreadStatus).
    void SetThreadStatus(Object* javaThread, i32 status);
    bool HoldsLock(VmThread& t, Object* o);
    VmLock& Lock() { return m_lock; }
    void YieldLock(VmThread& t);

    // Safepoints: compiled code polls the word, nonzero while a collection stops the threads running Java code.
    const std::atomic<u32>* SafepointWord() const { return &m_safepoint; }
    void Poll(VmThread& t) {
        if (m_safepoint.load(std::memory_order_relaxed))
            PollSlow(t);
    }
    // Called with the VM lock held: waits until no other thread runs Java code, which then stays stopped until the
    // world resumes.
    void StopTheWorld();
    void ResumeTheWorld();
    // Around a block outside the VM lock (a contended monitor): the thread becomes safe, and returns to what it ran.
    ThreadState EnterSafe(VmThread& t);
    void LeaveSafe(VmThread& t, ThreadState prev);

    VmThread* NewThread(usize slots = usize(1) << 20);
    void StartThread(VmThread& parent, Object* javaThread);
    void ForEachThread(const std::function<void(VmThread&)>& f);
    void ThreadExited(VmThread* t);

    usize ClassCount() const { return m_classes.size(); }
    // Threads ever made, and the most alive at once since the last reset, for the management beans.
    u64 StartedThreads() const { return m_startedThreads; }
    u32 PeakThreads() const { return m_peakThreads; }
    void ResetPeakThreads() { m_peakThreads = u32(m_threads.size()); }
    template <typename F> void ForEachClass(F&& f) {
        for (RClass* c : m_classes)
            if (c)
                f(*c);
    }
    void ForEachRoot(const std::function<void(Object*&)>& f);
    // Drops side-table entries of objects the collector found dead.
    // After a collection: maps each weakly held object to its new address, or to null when it died.
    void ProcessWeak(const std::function<Object*(Object*)>& forward);
    // Objects native code holds raw pointers to (JNI local and global references); they must not move.
    // Reference processing: the collector links cleared references through Reference.discovered onto the pending
    // list, which the Reference Handler thread takes.
    u32 ReferentOffset() const { return m_referentOffset; }
    u32 DiscoveredOffset() const { return m_discoveredOffset; }
    Object*& PendingReferences() { return m_pendingRefs; }
    void NotifyPendingReferences() { m_pendingRefsCv.notify_all(); }
    void WaitForPendingReferences() {
        while (!m_pendingRefs)
            m_pendingRefsCv.wait(m_lock);
    }
    void ForEachNativeHeld(const std::function<void(Object*)>& f);

    const std::vector<std::string>& ClassPathEntries() const { return m_classPath; }
    const std::vector<std::string>& Arguments() const { return m_args; }
    void SetProperty(std::string key, std::string value) { m_properties.emplace_back(std::move(key), std::move(value)); }
    const std::vector<std::pair<std::string, std::string>>& Properties() const { return m_properties; }
    ClassPath& GetClassPath() { return m_cp; }
    Object* SystemLoader() const { return m_systemLoader; }
    void SetSystemLoader(Object* l) { m_systemLoader = l; }
    bool Booted() const { return m_booted; }
    void Exit(int code);
    void Trace(std::string_view what);
    bool Tracing() const { return m_trace; }

    struct WellKnownClasses {
        RClass* object;
        RClass* string;
        RClass* klass;
        RClass* thread;
        RClass* byteArray;
        RClass* charArray;
        RClass* objectArray;
        RClass* stringArray;
    } wk{};

private:
    friend class Natives;
    bool Boot(VmThread& t);
    bool Link(RClass* rc);
    void SetDisplay(RClass* rc);
    void BuildDispatch(RClass* rc);
    std::vector<u32> m_vslot;
    std::vector<u32> m_islot;
    std::unordered_map<u64, std::vector<u32>> m_signatureSlots; // name and descriptor -> slots using them
    void InitStatics(RClass* rc);

    Universe& m_u;
    ClassPath& m_cp;
    std::vector<std::string> m_classPath;
    std::vector<std::string> m_args;
    std::vector<std::pair<std::string, std::string>> m_properties;
    std::unique_ptr<Interpreter> m_interp;
    std::unique_ptr<Natives> m_natives;
    std::unique_ptr<Heap> m_heap;
    std::vector<RClass*> m_classes;
    std::function<bool(VmThread&)> m_bootHook;
    std::vector<u32> m_fieldOffsets;
    RClass* m_primitives[u32(BasicType::Array) + 1] = {};
    // Interned strings by contents, as indexes into a dense table the collector walks quickly.
    std::unordered_map<std::u16string, u32> m_interned;
    std::vector<Object*> m_internedStrings;
    std::span<const u8> m_heapBytes;
    std::string m_dumpHeap;
    std::unique_ptr<HeapArchive> m_archive;
    bool m_archiveFailed = false;
    std::vector<Object*> m_constantStrings;
    std::vector<std::unique_ptr<VmThread>> m_threads;
    u64 m_startedThreads = 0;
    u32 m_peakThreads = 0;
    VmLock m_lock;
    alignas(64) std::atomic<u32> m_safepoint{0};
    u32 m_stopDepth = 0;
    void PollSlow(VmThread& t);
    // Monitors by index, in chunks that never move, so a lock word names one without a lock.
    static constexpr u32 MonitorChunk = 1024;
    static constexpr u32 MonitorChunks = 2048;
    std::atomic<Monitor*> m_monitorChunks[MonitorChunks] = {};
    std::vector<u32> m_freeMonitors;
    u32 m_monitorCount = 1;
    std::mutex m_monitorMu;
    Monitor* MonitorAt(u32 index) const { return &m_monitorChunks[index / MonitorChunk].load(std::memory_order_acquire)[index % MonitorChunk]; }
    Monitor* NewMonitor();
    void FreeMonitor(Monitor* m);
    bool Inflate(VmThread& t, Object* o);
    Monitor* Inflated(VmThread& t, Object* o, bool owned);
    void DeflateMonitors(const std::function<Object*(Object*)>& forward);
    // Threads by index; an index is free while its slot is null.
    std::vector<VmThread*> m_threadIndex = std::vector<VmThread*>(usize(OwnerMask >> OwnerShift) + 1);
    std::condition_variable_any m_threadsCv;
    Object* m_systemLoader = nullptr;
    u32 m_mirrorSlot = 0;
    u32 m_poolSlot = 0;
    u32 m_ifaceCount = 0;
    void SetInterfaceBits(RClass* rc);
    bool m_booted = false;
    bool m_trace = false;
    Object* m_pendingRefs = nullptr;
    std::condition_variable_any m_pendingRefsCv;
    u32 m_referentOffset = 0;
    u32 m_discoveredOffset = 0;
};

} // namespace Rift::Runtime
