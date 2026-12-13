#include "Rift/Runtime/Jit.h"

#include "Rift/HIR/GraphBuilder.h"
#include "Rift/HIR/Verifier.h"
#include "Rift/HIR/Printer.h"
#include "Rift/MIR/Mir.h"
#include "Rift/Opt/Boxes.h"
#include "Rift/Opt/Inline.h"
#include "Rift/Opt/Pipeline.h"
#include "Rift/Opt/IfConvert.h"
#include "Rift/Opt/DivConst.h"
#include "Rift/Opt/Intrinsics.h"
#include "Rift/Opt/Licm.h"
#include "Rift/Opt/LoopUnroll.h"
#include "Rift/Opt/LoopVersion.h"
#include "Rift/Opt/RangeChecks.h"
#include "Rift/Opt/Reassociate.h"
#include "Rift/Opt/ScalarReplace.h"
#include "Rift/Opt/Vectorize.h"
#include "Rift/Opt/Widen.h"
#include "Rift/R6/CodeGen.h"
#include "Rift/R6/X64.h"
#include "Rift/R6/Cpu.h"
#include "Rift/Runtime/Heap.h"
#include "Rift/Runtime/Image.h"
#include "Rift/Opt/Kernels.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/StringKernels.h"
#include "Rift/Lib/Natives/Natives.h"
#include "Rift/Lib/Natives/Support.h"
#include "Rift/Support/Sampler.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace Rift::Runtime {

namespace H = Rift::HIR;
namespace M = Rift::MIR;
using M::Ty;

namespace {

// ---------------------------------------------------------------------------------------------------------------
// Runtime helpers called from compiled code. All take the thread first and report exceptions through it.
// ---------------------------------------------------------------------------------------------------------------

enum class ThrowKind : u64 { Null, Bounds, DivZero, NegativeSize, ClassCast, Internal, Instantiation, StackOverflow, Overflow };

std::string JavaName(std::string_view internal) {
    std::string s(internal);
    std::replace(s.begin(), s.end(), '/', '.');
    return s;
}

// Helpers run from compiled Java code; those that touch VM state take the VM lock through a VmScope. The others are
// leaves: they neither block nor touch shared VM structures.

u64 HThrow(VmThread* t, u64 kind, u64 a, u64 b) {
    VmScope scope(*t);
    Vm& vm = *t->vm;
    switch (ThrowKind(kind)) {
    case ThrowKind::Null:
        vm.Throw(*t, "java/lang/NullPointerException");
        break;
    case ThrowKind::Bounds:
        vm.Throw(*t, "java/lang/ArrayIndexOutOfBoundsException",
                 std::format("Index {} out of bounds for length {}", i32(a), i32(b)));
        break;
    case ThrowKind::DivZero:
        vm.Throw(*t, "java/lang/ArithmeticException", "/ by zero");
        break;
    case ThrowKind::NegativeSize:
        vm.Throw(*t, "java/lang/NegativeArraySizeException", std::to_string(i32(a)));
        break;
    case ThrowKind::ClassCast: {
        auto* o = reinterpret_cast<Object*>(a);
        auto* target = reinterpret_cast<RClass*>(b);
        vm.Throw(*t, "java/lang/ClassCastException", vm.CastMessage(*t, o->klass, target));
        break;
    }
    case ThrowKind::Internal:
        vm.Throw(*t, "java/lang/InternalError", "reached unreachable code");
        break;
    case ThrowKind::Instantiation:
        vm.Throw(*t, "java/lang/InstantiationError", std::string(reinterpret_cast<RClass*>(a)->Name()));
        break;
    case ThrowKind::StackOverflow: {
        // Making the error runs Java code past the limit; like HotSpot's reserved zone, the limit steps aside
        // meanwhile, so that code does not overflow again.
        u64 limit = t->stackLimit;
        ULONG_PTR low, high;
        GetCurrentThreadStackLimits(&low, &high);
        t->stackLimit = low + (u64(256) << 10);
        vm.Throw(*t, "java/lang/StackOverflowError");
        t->stackLimit = limit;
        break;
    }
    case ThrowKind::Overflow:
        vm.Throw(*t, "java/lang/ArithmeticException",
                 a == 0   ? "integer overflow"
                 : a == 1 ? "long overflow"
                          : std::format("Overflow to represent absolute value of {}.MIN_VALUE", a == 2 ? "Integer" : "Long"));
        break;
    }
    return 0;
}

u64 HLinkError(VmThread* t, u64 sym) {
    VmScope scope(*t);
    std::string_view what = t->vm->Sym().Str(Symbol{u32(sym)});
    usize nl = what.find('\n');
    t->vm->Throw(*t, what.substr(0, nl), what.substr(nl + 1));
    return 0;
}

u64 HInitClass(VmThread* t, RClass* c) {
    VmScope scope(*t);
    t->vm->Initialize(*t, c);
    return 0;
}

u64 HNew(VmThread* t, RClass* c) {
    return reinterpret_cast<u64>(t->vm->New(*t, c));
}

u64 HNewArray(VmThread* t, RClass* c, u64 length) {
    return reinterpret_cast<u64>(t->vm->NewArray(*t, c, i32(length)));
}

u64 HNewMulti(VmThread* t, RClass* c, const u64* dims, u64 n) {
    VmScope scope(*t);
    std::vector<i32> d(n);
    for (u64 i = 0; i < n; ++i)
        d[i] = i32(dims[i]);
    return reinterpret_cast<u64>(t->vm->Native().NewMultiArray(*t, c, d));
}

u64 HAssignable(VmThread* t, RClass* from, RClass* to) {
    VmScope scope(*t);
    return t->vm->IsAssignable(from, to);
}

u64 HArrayStoreCheck(VmThread* t, Array* arr, Object* v) {
    VmScope scope(*t);
    if (!t->vm->IsAssignable(v->klass, arr->klass->component))
        t->vm->Throw(*t, "java/lang/ArrayStoreException", JavaName(v->klass->Name()));
    return 0;
}

u64 HInvoke(VmThread* t, JMethod* m, const u64* args, u64 n) {
    if (u64 r; m->IsNative() && Natives::TryCallBound(*t, m, args, u32(n), r))
        return r;
    VmScope scope(*t);
    return t->vm->Interp().Invoke(*t, m, args, u32(n));
}

// A native called from compiled code runs under the VM lock unless it is a leaf.
u64 HNative(VmThread* t, const u64* args, NativeFn fn, JMethod* m) {
    VmScope scope(*t);
    if (!m->IsNative())
        return fn(*t, args);
    NativeFrame frame(*t, m);
    return fn(*t, args);
}

// What a call slot's stub runs: the compiled calling convention, plus the method and its argument count the stub
// carries.
// A stub for a leaf native carries the native itself, flagged in the argument count, and calls it without the lock.
constexpr u64 LeafStub = 0x80000000;

u64 HStubInvoke(VmThread* t, u64 a0, u64 a1, u64 a2, const u64* rest, JMethod* m, u64 argc) {
    u64 args[256];
    args[0] = a0;
    args[1] = a1;
    args[2] = a2;
    for (u64 i = 3; i < (argc & 0xff); ++i)
        args[i] = rest[i - 3];
    if (argc & LeafStub)
        return reinterpret_cast<NativeFn>(m)(*t, args);
    if (u64 r; m->IsNative() && Natives::TryCallBound(*t, m, args, u32(argc), r))
        return r;
    VmScope scope(*t);
    return t->vm->Interp().Invoke(*t, m, args, u32(argc));
}

// A call-site cache. Compiled code compares the receiver class with the first two classes and calls the matching
// entry when its target is compiled; everything else goes through HInvokeVirtual, which looks through all slots
// without the lock and fills each slot once under it: a class never changes its slot's target. Sites that see more
// classes get six more slots, allocated when needed and never freed.
struct CacheSlots {
    RClass* klass[6] = {};
    JitEntry entry[6] = {};
    JMethod* target[6] = {};
};

struct InlineCache {
    RClass* klass[2] = {};
    JitEntry entry[2] = {};
    JMethod* target[2] = {};
    u32 next = 0;
    CacheSlots* more = nullptr;

    static constexpr u32 Slots = 8;
    RClass*& Klass(u32 i) { return i < 2 ? klass[i] : more->klass[i - 2]; }
    JitEntry& Entry(u32 i) { return i < 2 ? entry[i] : more->entry[i - 2]; }
    JMethod*& Target(u32 i) { return i < 2 ? target[i] : more->target[i - 2]; }
    // Slots filled so far, as threads without the lock may read them.
    u32 Filled() {
        return std::atomic_ref(klass[1]).load(std::memory_order_acquire) && std::atomic_ref(more).load(std::memory_order_acquire)
                   ? Slots
                   : 2;
    }
};

u64 HInvokeVirtual(VmThread* t, JMethod* m, const u64* args, u64 n, InlineCache* cache) {
    auto* recv = reinterpret_cast<Object*>(args[0]);
    if (recv) {
        for (u32 i = 0, filled = cache->Filled(); i < filled; ++i) {
            RClass* k = std::atomic_ref(cache->Klass(i)).load(std::memory_order_acquire);
            if (k != recv->klass) {
                if (!k)
                    break;
                continue;
            }
            if (JitEntry e = std::atomic_ref(cache->Entry(i)).load(std::memory_order_acquire))
                return e(t, args[0], n > 1 ? args[1] : 0, n > 2 ? args[2] : 0, args + 3);
            break;
        }
    }
    VmScope scope(*t);
    Vm& vm = *t->vm;
    if (!recv) {
        vm.Throw(*t, "java/lang/NullPointerException");
        return 0;
    }
    Jit& jit = vm.Interp().GetJit();
    if (vm.ISlot(m) != Vm::NoSlot)
        vm.EnsureItable(recv->klass, vm.Class(m->owner));
    u32 slot = 0;
    while (slot < cache->next && cache->Klass(slot) != recv->klass)
        ++slot;
    if (slot == cache->next)
        slot = InlineCache::Slots;
    JMethod* target;
    if (slot < InlineCache::Slots) {
        target = cache->Target(slot);
    } else {
        target = vm.Dispatch(recv->klass, m);
        if (!target) {
            vm.Throw(*t, "java/lang/AbstractMethodError",
                     std::format("{}.{}", recv->klass->Name(), vm.Sym().Str(m->name)));
            return 0;
        }
        if (cache->next < InlineCache::Slots) {
            if (cache->next == 2)
                std::atomic_ref(cache->more).store(new CacheSlots(), std::memory_order_release);
            slot = cache->next++;
            cache->Target(slot) = target;
            std::atomic_ref(cache->Entry(slot)).store(jit.Entry(target), std::memory_order_release);
            std::atomic_ref(cache->Klass(slot)).store(recv->klass, std::memory_order_release);
        }
    }
    u64 r = vm.Interp().Invoke(*t, target, args, u32(n));
    // The call may have compiled the target meanwhile.
    if (slot < InlineCache::Slots && cache->Target(slot) == target)
        std::atomic_ref(cache->Entry(slot)).store(jit.Entry(target), std::memory_order_release);
    return r;
}

u64 HInvokeHandle(VmThread* t, JMethod* m, u64 desc, const u64* args, u64 n) {
    VmScope scope(*t);
    return t->vm->Native().InvokeHandle(*t, m, Symbol{u32(desc)}, args, u32(n));
}

// A compiled call site's record of the downcall handle it calls, kept in the storage of an inline cache.
struct DowncallCache {
    Object* handle; // plus one
    void* fn;
    u64 flags;
    i64 retSize, retAlign;
};
static_assert(sizeof(DowncallCache) <= sizeof(InlineCache));
constexpr i64 DowncallCritical = 1, DowncallUnbound = 2;

// A downcall site's general path, which also fills its cache once the handle proves to be a fast downcall.
u64 HInvokeDowncall(VmThread* t, JMethod* m, u64 desc, const u64* args, u64 n, InlineCache* cache) {
    VmScope scope(*t);
    auto* handle = reinterpret_cast<Object*>(args[0]);
    u64 r = t->vm->Native().InvokeHandle(*t, m, Symbol{u32(desc)}, args, u32(n));
    if (t->exception || !handle)
        return r;
    // Recorded handles are pinned: the pointer is still the handle after the call.
    auto* f = const_cast<FastDowncall*>(FindFastDowncall(handle));
    if (f && FastDowncallMatches(*t, handle, *f, Symbol{u32(desc)})) {
        auto* c = reinterpret_cast<DowncallCache*>(cache);
        c->fn = f->fn;
        c->flags = u64(f->critical ? DowncallCritical : 0) | u64(f->fn ? 0 : DowncallUnbound);
        c->retSize = f->retSize;
        c->retAlign = f->retAlign;
        std::atomic_ref(c->handle).store(reinterpret_cast<Object*>(reinterpret_cast<uintptr_t>(handle) + 1),
                                         std::memory_order_release);
    }
    return r;
}

u64 HWrapAddress(VmThread* t, u64 raw, InlineCache* cache) {
    VmScope scope(*t);
    auto* c = reinterpret_cast<DowncallCache*>(cache);
    return Ret(WrapAddress(*t, raw, c->retSize, c->retAlign));
}

u64 HResolveConstant(VmThread* t, JMethod* m, u64 op, u64 aux) {
    VmScope scope(*t);
    return t->vm->Native().ResolveConstant(*t, m, H::Op(op), aux);
}

u64 HMonitorEnter(VmThread* t, Object* o) {
    t->vm->MonitorEnter(*t, o);
    return 0;
}

u64 HMonitorExit(VmThread* t, Object* o) {
    if (!t->vm->MonitorExit(*t, o)) {
        VmScope scope(*t);
        t->vm->Throw(*t, "java/lang/IllegalMonitorStateException");
    }
    return 0;
}

u64 HTierUp(VmThread* t, JMethod* m) {
    VmScope scope(*t);
    t->vm->Interp().GetJit().TierUp(*t, m);
    return 0;
}

// Counts a receiver class that is not among the first two of a site, adding it while there is room.
u64 HProfileReceiver(SiteCache* c, RClass* k) {
    ++c->count;
    if (c->mega)
        return 0;
    for (u32 i = 0; i < SiteClasses; ++i) {
        if (!c->seen[i])
            c->seen[i] = k;
        if (c->seen[i] == k) {
            ++c->hits[i];
            return 0;
        }
    }
    c->mega = true;
    return 0;
}

u64 HYield(VmThread* t) {
    t->vm->Poll(*t);
    return 0;
}

u64 HFRem32(u64 a, u64 b) {
    return std::bit_cast<u32>(std::fmod(std::bit_cast<f32>(u32(a)), std::bit_cast<f32>(u32(b))));
}

u64 HFRem64(u64 a, u64 b) { return std::bit_cast<u64>(std::fmod(std::bit_cast<f64>(a), std::bit_cast<f64>(b))); }
u64 HRound64(u64 a, u64 mode) {
    f64 x = std::bit_cast<f64>(a);
    f64 r = mode == 0 ? std::nearbyint(x) : mode == 1 ? std::floor(x) : mode == 2 ? std::ceil(x) : std::trunc(x);
    return std::bit_cast<u64>(r);
}
u64 HRound32(u64 a, u64 mode) {
    f32 x = std::bit_cast<f32>(u32(a));
    f32 r = mode == 0 ? std::nearbyint(x) : mode == 1 ? std::floor(x) : mode == 2 ? std::ceil(x) : std::trunc(x);
    return std::bit_cast<u32>(r);
}
u64 HFma64(u64 a, u64 b, u64 c) {
    return std::bit_cast<u64>(std::fma(std::bit_cast<f64>(a), std::bit_cast<f64>(b), std::bit_cast<f64>(c)));
}
u64 HFma32(u64 a, u64 b, u64 c) {
    return std::bit_cast<u32>(
        std::fma(std::bit_cast<f32>(u32(a)), std::bit_cast<f32>(u32(b)), std::bit_cast<f32>(u32(c))));
}

u64 HMemMove(u64 dst, u64 src, u64 bytes) {
    std::memmove(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), bytes);
    return 0;
}

template <typename F> i64 Fn(F* f) { return i64(reinterpret_cast<uintptr_t>(f)); }

#define RIFT_JIT_HELPERS(X)                                                                                            \
    X(HThrow) X(HLinkError) X(HInitClass) X(HNew) X(HNewArray) X(HNewMulti) X(HAssignable) X(HArrayStoreCheck)         \
    X(HInvoke) X(HInvokeVirtual) X(HInvokeHandle) X(HInvokeDowncall) X(HWrapAddress) X(HResolveConstant) X(HMonitorEnter) X(HMonitorExit) X(HYield)       \
    X(HTierUp) X(HProfileReceiver) X(HNative)                                                                         \
    X(HFRem32) X(HFRem64) X(HRound64) X(HRound32) X(HFma64) X(HFma32) X(HMemMove)                                     \
    X(KHashCode) X(KMismatch) X(KLatin1IndexOfChar) X(KLatin1IndexOf) X(KLatin1IndexOfAll) X(KLatin1Equals)            \
    X(KLatin1CompareTo) X(KUtf16IndexOfChar) X(KCountPositives) X(KInflate) X(KCompress) X(KUtf16IndexOf)              \
    X(KUtf16IndexOfAll) X(KUtf16IndexOfLatin1) X(KUtf16IndexOfLatin1All)

i64 KernelFn(Opt::Kernel k) {
    switch (k) {
    case Opt::Kernel::HashCode: return Fn(&KHashCode);
    case Opt::Kernel::Mismatch: return Fn(&KMismatch);
    case Opt::Kernel::Latin1IndexOfChar: return Fn(&KLatin1IndexOfChar);
    case Opt::Kernel::Latin1IndexOf: return Fn(&KLatin1IndexOf);
    case Opt::Kernel::Latin1IndexOfAll: return Fn(&KLatin1IndexOfAll);
    case Opt::Kernel::Latin1Equals: return Fn(&KLatin1Equals);
    case Opt::Kernel::Latin1CompareTo: return Fn(&KLatin1CompareTo);
    case Opt::Kernel::Utf16IndexOfChar: return Fn(&KUtf16IndexOfChar);
    case Opt::Kernel::Utf16IndexOf: return Fn(&KUtf16IndexOf);
    case Opt::Kernel::Utf16IndexOfAll: return Fn(&KUtf16IndexOfAll);
    case Opt::Kernel::Utf16IndexOfLatin1: return Fn(&KUtf16IndexOfLatin1);
    case Opt::Kernel::Utf16IndexOfLatin1All: return Fn(&KUtf16IndexOfLatin1All);
    case Opt::Kernel::CountPositives: return Fn(&KCountPositives);
    case Opt::Kernel::Inflate: return Fn(&KInflate);
    case Opt::Kernel::Compress: return Fn(&KCompress);
    default: return 0;
    }
}

// Method handle forms are spun at run time and named by a counter, so an image cannot name them. Call site classes
// are named by their site and spun again on demand.
// Classes the class library spins at run time, which are hidden: java/lang/invoke/LambdaForm$MH/0x....
bool Generated(std::string_view name) {
    for (usize at = name.find("LambdaForm$"); at != std::string_view::npos; at = name.find("LambdaForm$", at + 1)) {
        usize i = at + 11;
        while (i < name.size() && std::isalnum(u8(name[i])))
            ++i;
        if (i < name.size() && name[i] == '/')
            return true;
    }
    return false;
}

struct HelperInfo {
    const char* name;
    i64 address;
};

const std::vector<HelperInfo>& Helpers() {
#define RIFT_HELPER_ENTRY(n) HelperInfo{#n, Fn(&n)},
    static const std::vector<HelperInfo> helpers = {RIFT_JIT_HELPERS(RIFT_HELPER_ENTRY)};
#undef RIFT_HELPER_ENTRY
    return helpers;
}

const char* HelperName(i64 address) {
    for (const HelperInfo& h : Helpers())
        if (h.address == address)
            return h.name;
    return nullptr;
}
i64 Ptr(const void* p) { return i64(reinterpret_cast<uintptr_t>(p)); }

constexpr i64 OffException = offsetof(VmThread, exception);
constexpr i64 OffCaught = offsetof(VmThread, caught);
constexpr i64 OffTop = offsetof(VmThread, top);
constexpr i64 OffStackLimit = offsetof(VmThread, stackLimit);
constexpr i64 OffTlab = offsetof(VmThread, tlab);
constexpr i64 OffJniEnv = offsetof(VmThread, jniEnv);
constexpr i64 OffJavaThread = offsetof(VmThread, javaThread);
constexpr i64 OffInNative = offsetof(VmThread, inNative);
static_assert(sizeof(VmThread::inNative) == 1);
constexpr i64 OffSavedRegs = offsetof(VmThread, savedRegs);
constexpr i64 OffState = offsetof(VmThread, state);
// A JNI call's local references go when it returns: compiled code puts the end of each list back. The lists hold
// trivially destructible pointers and counts, and an MSVC vector is its first, last and end pointers.
static_assert(sizeof(std::vector<Object*>) == 24 && sizeof(std::vector<usize>) == 24);
constexpr i64 OffJniLocalsEnd = offsetof(VmThread, jniLocals) + 8;
constexpr i64 OffJniFramesEnd = offsetof(VmThread, jniFrames) + 8;
static_assert(offsetof(VmThread, savedRsp) == offsetof(VmThread, savedRegs) + 256);
constexpr i64 OffFrameParent = offsetof(Frame, parent);
constexpr i64 OffFrameCode = offsetof(Frame, code);
constexpr i64 OffFrameSlots = offsetof(Frame, slots);
constexpr i64 OffFramePc = offsetof(Frame, pc);
constexpr i64 OffKlass = offsetof(Object, klass);
constexpr i64 OffFlags = offsetof(Object, flags);
constexpr i64 OffThreadIndex = offsetof(VmThread, index);
constexpr i64 OffLength = offsetof(Array, length);
constexpr i64 OffInit = offsetof(RClass, init);
constexpr i64 OffComponent = offsetof(RClass, component);
constexpr i64 OffDisplay = offsetof(RClass, display);
constexpr i64 OffLastSuper = offsetof(RClass, lastSuper);
constexpr i64 OffIfaceWord = offsetof(RClass, ifaceWord);
constexpr i64 OffIfaceMask = offsetof(RClass, ifaceMask);
constexpr i64 OffIfaceWords = offsetof(RClass, ifaceWords);
constexpr i64 OffIfaceBits = offsetof(RClass, ifaceBits);
constexpr i64 OffVtable = offsetof(RClass, vtableData);
constexpr i64 OffVcalls = offsetof(RClass, vcalls);
constexpr i64 OffItable = offsetof(RClass, itable);
constexpr i64 OffMethodId = offsetof(JMethod, id);

Symbol CallSiteDescriptor(JMethod* m, u32 bci) {
    const Code* c = m->info ? m->info->code : nullptr;
    if (!c || bci + 2 >= c->bytecode.size())
        return m->desc;
    u16 index = u16(c->bytecode[bci + 1] << 8 | c->bytecode[bci + 2]);
    MemberRef ref;
    if (!m->owner->file->pool.Member(index, ref))
        return m->desc;
    return ref.desc;
}

Ty MirTy(H::Type t) {
    switch (t) {
    case H::Type::Void:
        return Ty::Void;
    case H::Type::I64:
    case H::Type::Ref:
        return Ty::I64;
    case H::Type::F32:
        return Ty::F32;
    case H::Type::F64:
        return Ty::F64;
    case H::Type::V256:
        return Ty::V256;
    default:
        return Ty::I32;
    }
}

M::Mem LoadMem(H::Type t) {
    switch (t) {
    case H::Type::Bool:
        return M::Mem::U8;
    case H::Type::I8:
        return M::Mem::I8;
    case H::Type::U16:
        return M::Mem::U16;
    case H::Type::I16:
        return M::Mem::I16;
    case H::Type::I32:
        return M::Mem::I32;
    case H::Type::F32:
        return M::Mem::F32;
    case H::Type::F64:
        return M::Mem::F64;
    default:
        return M::Mem::U64;
    }
}

M::Mem StoreMem(H::Type t) {
    switch (t) {
    case H::Type::Bool:
    case H::Type::I8:
        return M::Mem::U8;
    case H::Type::U16:
    case H::Type::I16:
        return M::Mem::U16;
    case H::Type::I32:
        return M::Mem::U32;
    case H::Type::F32:
        return M::Mem::F32;
    case H::Type::F64:
        return M::Mem::F64;
    default:
        return M::Mem::U64;
    }
}

u32 TypeShift(H::Type t) {
    switch (t) {
    case H::Type::Bool:
    case H::Type::I8:
        return 0;
    case H::Type::U16:
    case H::Type::I16:
        return 1;
    case H::Type::I32:
    case H::Type::F32:
        return 2;
    default:
        return 3;
    }
}

M::Cond MirCond(H::Cond c) { return M::Cond(u8(c)); }

// ---------------------------------------------------------------------------------------------------------------
// HIR -> MIR lowering against the live runtime layout.
// ---------------------------------------------------------------------------------------------------------------

class Lowering {
public:
    Lowering(Vm& vm, VmThread& t, H::Graph& g, M::Function& f, MethodCode& frameCode, std::deque<InlineCache>& caches,
             JitEntry* table, bool aot = false, u32* counter = nullptr, u32 tierUp = 0)
        : m_vm(vm), m_t(t), G(g), F(f), m_frameCode(frameCode), m_caches(caches), m_table(table), m_aot(aot),
          m_counter(counter), m_tierUp(tierUp) {}

    u32 CacheCount() const { return m_cacheCount; }
    const std::vector<std::pair<std::string, u64>>& Checks() const { return m_checks; }

    bool Run(std::string& error);

private:
    using MV = M::ValueId;
    using MB = M::BlockId;

    // Emission into the current block.
    MV E(M::Op op, Ty ty, std::initializer_list<MV> ops = {}, i64 imm = 0) { return F.Emit(m_cur, op, ty, ops, imm); }
    MV K(i64 v, Ty ty = Ty::I64) { return F.Emit(m_cur, M::Op::Const, ty, {}, v); }
    MV Ld(M::Mem mem, Ty ty, MV base, i64 disp, MV index = M::None, u8 scale = 1) {
        MV v = index == M::None ? E(M::Op::Load, ty, {base}, disp) : E(M::Op::Load, ty, {base, index}, disp);
        F.I(v).mem = mem;
        F.I(v).scale = scale;
        return v;
    }
    void St(M::Mem mem, MV base, i64 disp, MV value, MV index = M::None, u8 scale = 1) {
        MV v = index == M::None ? E(M::Op::Store, Ty::Void, {base, value}, disp)
                                : E(M::Op::Store, Ty::Void, {base, index, value}, disp);
        F.I(v).mem = mem;
        F.I(v).scale = scale;
    }
    MV Tagged(MV v) {
        F.I(v).bci = m_site;
        return v;
    }
    MV Call(i64 fn, Ty ty, const std::vector<MV>& args) {
        MV v = Tagged(F.EmitN(m_cur, M::Op::Call, ty, args, fn));
        if (m_aot) {
            if (const char* n = HelperName(fn))
                F.I(v).sym = F.Symbol(std::string("fn:") + n);
            else
                Unrelocatable("call");
        }
        return v;
    }
    MV CallNamed(i64 fn, std::string_view sym, Ty ty, const std::vector<MV>& args) {
        if (m_aot && Generated(sym))
            Unrelocatable(sym);
        MV v = Tagged(F.EmitN(m_cur, M::Op::Call, ty, args, fn));
        if (m_aot)
            F.I(v).sym = F.Symbol(sym);
        return v;
    }
    // An address that names a runtime entity: a plain constant for the JIT, a relocated symbol for an image.
    MV KS(const void* p, std::string_view sym) {
        if (!m_aot)
            return K(Ptr(p));
        if (Generated(sym))
            Unrelocatable(sym);
        MV v = F.Emit(m_cur, M::Op::Sym, Ty::I64, {}, Ptr(p));
        F.I(v).sym = F.Symbol(sym);
        return v;
    }
    MV KId(i64 v, std::string_view sym) {
        if (!m_aot)
            return K(v);
        MV r = F.Emit(m_cur, M::Op::Sym, Ty::I64, {}, v);
        F.I(r).sym = F.Symbol(sym);
        return r;
    }
    std::string Str(Symbol s) const { return std::string(m_vm.Sym().Str(s)); }
    std::string ClassSym(RClass* c) const { return "class:" + std::string(c->Name()); }
    std::string MethodKey(JMethod* m) const { return Str(m->owner->name) + "." + Str(m->name) + Str(m->desc); }
    std::string FieldKey(JField* f) const { return Str(f->owner->name) + "." + Str(f->name) + ":" + Str(f->desc); }
    std::string StaticSym(JField* f) const { return "static:" + FieldKey(f); }
    MV KClass(RClass* c) { return KS(c, ClassSym(c)); }
    MV KMethod(JMethod* m) { return KS(m, "method:" + MethodKey(m)); }
    // A JNI native called straight from compiled code once its first call bound it.
    bool DirectJni(JMethod* m, H::ValueId v) const {
        H::Op op = G.V(v).op;
        return m->IsNative() && !m->IsSynchronized() && (op == H::Op::InvokeStatic || op == H::Op::InvokeSpecial) &&
               G.OperandCount(v) <= 56 && !m_vm.Native().Find(m);
    }
    MV CallJni(JMethod* m, H::ValueId v);
    MV DowncallSite(H::ValueId v, JMethod* m);
    MV CallNative(JMethod* m, MV area) {
        NativeFn fn = m_vm.Native().Find(m);
        if (m_vm.Native().IsLeaf(fn))
            return CallNamed(Fn(fn), "native:" + MethodKey(m), Ty::I64, {m_thread, area});
        MV f = KS(reinterpret_cast<const void*>(fn), "native:" + MethodKey(m));
        return Call(Fn(&HNative), Ty::I64, {m_thread, area, f, KMethod(m)});
    }
    void Unrelocatable(std::string_view what) {
        if (m_aot && m_aotError.empty())
            m_aotError = std::format("not relocatable: {}", what);
    }
    MV Cmp(M::Cond c, MV a, MV b) {
        MV v = E(M::Op::Cmp, Ty::I32, {a, b});
        F.I(v).cond = c;
        return v;
    }
    MV FCmp(M::Cond c, MV a, MV b) {
        MV v = E(M::Op::FCmp, Ty::I32, {a, b});
        F.I(v).cond = c;
        return v;
    }
    MB NewBlock(bool cold = false) {
        MB b = F.NewBlock();
        F.B(b).cold = cold;
        return b;
    }
    // Ends the current block with a branch; continues in the false successor when it is the fallthrough.
    void Branch(MV c, MB t, MB f) { F.Branch(m_cur, c, t, f); }

    MV Get(H::ValueId v) const { return m_map[v]; }
    MV Canon(H::Type t, MV v);
    MV To64(H::Type t, MV v);
    MV From64(H::Type t, MV r);
    MV ZeroOf(Ty ty) { return K(0, ty); }

    void SetSite(u32 bci);
    void PushFrame();
    void PopFrame();
    bool IsLeaf(const std::vector<H::BlockId>& rpo) const;
    MB Unwind();
    MB Dispatch(H::BlockId hb, u32 succ);
    MB ExitTarget();
    void CheckException();
    MB ThrowBlock(ThrowKind kind, MV a, MV b, u32 bci);
    void Guard(MV failed, MB throwBlock) {
        MB cont = NewBlock();
        Branch(failed, throwBlock, cont);
        m_cur = cont;
    }
    std::vector<MV> EdgeArgs(H::BlockId hb, u32 succ);
    MV StoreArgs(H::ValueId v, u32 first);
    std::vector<MV> EntryArgs(MV target, H::ValueId v);
    // Whether invoke v is System.arraycopy between primitive arrays of one element type; shift is its log2 size.
    bool PrimitiveArrayCopy(H::ValueId v, JMethod* m, u32& shift) {
        if (Str(m->owner->name) != "java/lang/System" || Str(m->name) != "arraycopy" || G.OperandCount(v) != 5)
            return false;
        JClass* a = G.StampOf(G.Operand(v, 0)).klass;
        JClass* b = G.StampOf(G.Operand(v, 2)).klass;
        if (!a || a != b || a->dimensions != 1 || a->elementType == BasicType::Object || !m_vm.Native().Find(m))
            return false;
        shift = m_vm.Class(a)->elemShift;
        return true;
    }

    bool LowerValue(H::ValueId v);
    MV LowerIntrinsic(H::ValueId v);
    MV FRound(Ty ty, MV a, u32 mode);
    MV Popcount(Ty ty, MV a);
    MV FAbsBits(Ty ty, MV a);
    bool LowerTerminator(H::BlockId hb, H::ValueId v);
    void Poll();
    MV Allocate(MV bytes, RClass* klass, MV length, const std::function<MV()>& slow);

    Vm& m_vm;
    VmThread& m_t;
    H::Graph& G;
    M::Function& F;
    MethodCode& m_frameCode;
    std::deque<InlineCache>& m_caches;
    JitEntry* m_table;
    u32* m_counter; // first-tier code counts entries and loop iterations here
    u32 m_tierUp;
    // Counting stops at the tier-up threshold: past it, threads running the same loop only read the counter, and
    // its cache line stays shared.
    // The lock word of a thin lock this thread holds once.
    MV LockId() {
        MV index = Ld(M::Mem::U32, Ty::I32, m_thread, OffThreadIndex);
        return E(M::Op::Or, Ty::I32, {E(M::Op::Shl, Ty::I32, {index, K(OwnerShift, Ty::I32)}), K(i64(LockBit), Ty::I32)});
    }
    void Count() {
        MV addr = K(Ptr(m_counter));
        MV n = Ld(M::Mem::U32, Ty::I32, addr, 0);
        MB inc = NewBlock(), done = NewBlock();
        Branch(Cmp(M::Cond::Below, n, K(i64(m_tierUp), Ty::I32)), inc, done);
        m_cur = inc;
        St(M::Mem::U32, addr, 0, E(M::Op::Add, Ty::I32, {n, K(1, Ty::I32)}));
        F.Jump(m_cur, done);
        m_cur = done;
    }
    // Profiles stop with the counter, for the same reason.
    MB Profiling(MB done) {
        if (!m_counter)
            return done;
        MB on = NewBlock();
        Branch(Cmp(M::Cond::Below, Ld(M::Mem::U32, Ty::I32, K(Ptr(m_counter)), 0), K(i64(m_tierUp), Ty::I32)), on, done);
        m_cur = on;
        return on;
    }
    bool m_aot = false;
    std::string m_aotError;
    std::vector<std::pair<std::string, u64>> m_checks;
    // 1 when class k implements interface target: its bit, read through the target's word and mask, is set.
    MV ImplementsBit(MV k, RClass* target) {
        MV t = KClass(target);
        MV word = Ld(M::Mem::U32, Ty::I32, t, OffIfaceWord);
        MB in = NewBlock(), join = NewBlock();
        MV res = F.AddParam(join, Ty::I32);
        F.Branch(m_cur, Cmp(M::Cond::Below, word, Ld(M::Mem::U32, Ty::I32, k, OffIfaceWords)), in, join, {},
                 {K(0, Ty::I32)});
        m_cur = in;
        MV bits = Ld(M::Mem::U64, Ty::I64, k, OffIfaceBits);
        MV w = Ld(M::Mem::U64, Ty::I64, bits, 0, E(M::Op::ZExt32, Ty::I64, {word}), 8);
        MV hit = E(M::Op::And, Ty::I64, {w, Ld(M::Mem::U64, Ty::I64, t, OffIfaceMask)});
        F.Jump(m_cur, join, {Cmp(M::Cond::Ne, hit, K(0))});
        m_cur = join;
        return res;
    }

    void Check(std::string key, u64 value) {
        if (m_aot)
            m_checks.push_back({std::move(key), value});
    }
    u32 m_cacheCount = 0;
    std::vector<MV> m_map;
    std::vector<MB> m_head;
    std::unordered_map<H::BlockId, MB> m_dispatch;
    MB m_unwind = M::None;
    MB m_cur = M::None;
    H::BlockId m_hb = 0;
    MV m_thread = M::None, m_frame = M::None, m_argArea = M::None;
    MV m_pollAddr = M::None; // the safepoint word, which loops poll; defined once so it can stay in a register
    MV m_bump = M::None;     // the thread's allocation buffer, for functions that allocate
    std::unordered_map<u64, MB> m_throwers; // the throwing block by kind and exit
    u32 m_site = M::None;                   // the site of the calls being lowered
    H::ValueId m_value = NoIndex;           // the value being lowered
    bool m_leaf = false;
    std::string m_error;
};

M::ValueId Lowering::Canon(H::Type t, MV v) {
    switch (t) {
    case H::Type::Bool:
        return E(M::Op::Bool, Ty::I32, {v});
    case H::Type::I8:
        return E(M::Op::SExt8, Ty::I32, {v});
    case H::Type::U16:
        return E(M::Op::ZExt16, Ty::I32, {v});
    case H::Type::I16:
        return E(M::Op::SExt16, Ty::I32, {v});
    default:
        return v;
    }
}

// The canonical 64-bit slot form of a value, as interpreter frames and argument arrays hold it.
M::ValueId Lowering::To64(H::Type t, MV v) {
    switch (t) {
    case H::Type::I64:
    case H::Type::Ref:
        return v;
    case H::Type::F32:
        return E(M::Op::ZExt32, Ty::I64, {E(M::Op::FToBits, Ty::I32, {v})});
    case H::Type::F64:
        return E(M::Op::FToBits, Ty::I64, {v});
    default:
        return E(M::Op::SExt32, Ty::I64, {v});
    }
}

M::ValueId Lowering::From64(H::Type t, MV r) {
    switch (t) {
    case H::Type::I64:
    case H::Type::Ref:
        return r;
    case H::Type::F32:
        return E(M::Op::BitsToF, Ty::F32, {r});
    case H::Type::F64:
        return E(M::Op::BitsToF, Ty::F64, {r});
    default:
        return Canon(t, E(M::Op::Trunc, Ty::I32, {r}));
    }
}

void Lowering::SetSite(u32 bci) {
    if (m_leaf)
        PushFrame(); // a leaf only gets a frame on its way out with an exception
    Insn in{};
    in.bci = bci;
    m_frameCode.insns.push_back(in);
    // The calls that follow name the site by their return addresses.
    m_site = u32(m_frameCode.insns.size() - 1);
    if (u32 frame = m_value == NoIndex ? 0 : G.InlineOf(m_value)) {
        if (m_frameCode.inlinedStore.size() < G.inlineFrames.size())
            for (usize i = m_frameCode.inlinedStore.size(); i < G.inlineFrames.size(); ++i)
                m_frameCode.inlinedStore.push_back(
                    {G.inlineFrames[i].method, G.inlineFrames[i].bci, G.inlineFrames[i].parent});
        m_frameCode.inlinedSiteStore.push_back(m_site);
        m_frameCode.inlinedFrameStore.push_back(frame);
    }
}

void Lowering::PushFrame() {
    St(M::Mem::U64, m_frame, OffFrameParent, Ld(M::Mem::U64, Ty::I64, m_thread, OffTop));
    St(M::Mem::U64, m_frame, OffFrameCode, KS(&m_frameCode, "self:frame"));
    St(M::Mem::U32, m_frame, OffFramePc, K(0, Ty::I32));
    St(M::Mem::U64, m_thread, OffTop, m_frame);
}

void Lowering::PopFrame() {
    St(M::Mem::U64, m_thread, OffTop, Ld(M::Mem::U64, Ty::I64, m_frame, OffFrameParent));
}

// A leaf calls nothing outside its cold throwing paths and never catches, so it needs neither a stack depth check
// nor a frame on its normal paths.
bool Lowering::IsLeaf(const std::vector<H::BlockId>& rpo) const {
    for (H::BlockId b : rpo) {
        H::ValueId term = G.Terminator(b);
        if (term != NoIndex && (G.V(term).op == H::Op::TryJump || (G.V(term).op == H::Op::Throw && !G.B(b).succs.empty())))
            return false;
        for (H::ValueId v = G.B(b).first; v != NoIndex; v = G.V(v).next) {
            const H::Value& x = G.V(v);
            switch (x.op) {
            case H::Op::New:
            case H::Op::Box:
            case H::Op::NewArray:
            case H::Op::NewMultiArray:
            case H::Op::MonitorEnter:
            case H::Op::MonitorExit:
            case H::Op::ConstMethodType:
            case H::Op::ConstMethodHandle:
            case H::Op::ConstDynamic:
            case H::Op::LinkError:
            case H::Op::ClassInit:
            case H::Op::CheckCast:
            case H::Op::InstanceOf:
            case H::Op::ArrayStoreCheck:
            case H::Op::Unreachable:
                return false;
            case H::Op::Rem:
                if (H::IsFloat(x.type))
                    return false;
                break;
            case H::Op::Intrinsic: {
                // Fallbacks for missing instruction set extensions call out.
                auto id = Opt::Intrinsic(x.aux);
                using enum Opt::Intrinsic;
                if (((id == FloorD || id == CeilD || id == RintD || id == RoundF || id == RoundD) && !R6::Target().sse41) ||
                    ((id == FmaF || id == FmaD) && !R6::Target().fma))
                    return false;
                break;
            }
            default:
                if (H::IsInvoke(x.op))
                    return false;
                break;
            }
        }
    }
    return true;
}

M::BlockId Lowering::Unwind() {
    if (m_unwind != M::None)
        return m_unwind;
    MB saved = m_cur;
    m_unwind = m_cur = NewBlock(true);
    PopFrame();
    F.Ret(m_cur, K(0));
    m_cur = saved;
    return m_unwind;
}

// A block that hands the pending exception to the handler along successor succ of hb.
M::BlockId Lowering::Dispatch(H::BlockId hb, u32 succ) {
    if (auto it = m_dispatch.find(hb); it != m_dispatch.end())
        return it->second;
    MB saved = m_cur;
    MB d = m_cur = NewBlock(true);
    m_dispatch[hb] = d;
    St(M::Mem::U64, m_thread, OffCaught, Ld(M::Mem::U64, Ty::I64, m_thread, OffException));
    St(M::Mem::U64, m_thread, OffException, K(0));
    F.Jump(d, m_head[G.B(hb).succs[succ].target], EdgeArgs(hb, succ));
    m_cur = saved;
    return d;
}

M::BlockId Lowering::ExitTarget() {
    H::ValueId term = G.Terminator(m_hb);
    if (term != NoIndex && G.V(term).op == H::Op::TryJump)
        return Dispatch(m_hb, 1);
    return Unwind();
}

void Lowering::CheckException() {
    MV ex = Ld(M::Mem::U64, Ty::I64, m_thread, OffException);
    MB cont = NewBlock();
    Branch(Cmp(M::Cond::Ne, ex, K(0)), ExitTarget(), cont);
    m_cur = cont;
}

// A site's throw block only passes its site and operands on to the one block per kind and exit that throws, which
// also gives a leaf its frame.
M::BlockId Lowering::ThrowBlock(ThrowKind kind, MV a, MV b, u32 bci) {
    MB saved = m_cur;
    MB exit = ExitTarget();
    u64 key = u64(kind) << 32 | exit;
    auto it = m_throwers.find(key);
    if (it == m_throwers.end()) {
        MB shared = m_cur = NewBlock(true);
        MV pc = F.AddParam(shared, Ty::I32);
        MV pa = F.AddParam(shared, Ty::I64);
        MV pb = F.AddParam(shared, Ty::I64);
        if (m_leaf)
            PushFrame();
        St(M::Mem::U32, m_frame, OffFramePc, pc);
        u32 site = std::exchange(m_site, FrameInfo::ExplicitSite);
        Call(Fn(&HThrow), Ty::I64, {m_thread, K(i64(kind)), pa, pb});
        m_site = site;
        F.Jump(m_cur, exit);
        it = m_throwers.emplace(key, shared).first;
    }
    Insn in{};
    in.bci = bci;
    m_frameCode.insns.push_back(in);
    MB tb = m_cur = NewBlock(true);
    auto wide = [&](MV x) {
        if (x == M::None)
            return K(0);
        return F.I(x).ty == Ty::I32 ? E(M::Op::ZExt32, Ty::I64, {x}) : x;
    };
    MV wa = wide(a), wb = wide(b);
    F.Jump(m_cur, it->second, {K(i64(m_frameCode.insns.size() - 1), Ty::I32), wa, wb});
    m_cur = saved;
    return tb;
}

std::vector<M::ValueId> Lowering::EdgeArgs(H::BlockId hb, u32 succ) {
    std::vector<H::ValueId> scratch;
    auto args = G.EdgeArgs(hb, succ, scratch);
    std::vector<MV> out;
    out.reserve(args.size());
    for (H::ValueId a : args)
        out.push_back(Get(a));
    return out;
}

// The operands of a call to compiled code: thread, the first RegisterArgs arguments in registers, and the argument
// area holding the rest.
std::vector<M::ValueId> Lowering::EntryArgs(MV target, H::ValueId v) {
    std::vector<MV> out{target, m_thread};
    u32 n = G.OperandCount(v);
    for (u32 i = 0; i < n && i < RegisterArgs; ++i) {
        H::ValueId o = G.Operand(v, i);
        H::Type t = G.V(o).type;
        out.push_back(t == H::Type::F32 || t == H::Type::F64 ? To64(t, Get(o)) : Get(o));
    }
    if (n > RegisterArgs) {
        for (u32 i = RegisterArgs; i < n; ++i) {
            H::ValueId o = G.Operand(v, i);
            St(M::Mem::U64, m_argArea, 8 * i64(i - RegisterArgs), To64(G.V(o).type, Get(o)));
        }
        out.push_back(m_argArea);
    }
    return out;
}

// Stores the operands of v from index first on into the argument area in their slot form.
// The native's arguments in its own calling convention: the JNI environment, the class or receiver, then the
// Java arguments. All of them also stay in the argument area of this frame, where a collection running while the
// native does finds the references among them. The thread is safe for collections during the call and checks for
// one on its way back. Until a first call through the VM binds the native (or for a thread without a JNI
// environment), the VM calls it.
// A call of a method handle that may be a downcall. The site's cache names the one downcall handle it has seen; when
// the handle is that one, the function is called right here, as compiled code calls a C function.
M::ValueId Lowering::DowncallSite(H::ValueId v, JMethod* m) {
    const H::Value& x = G.V(v);
    std::string_view name = m_vm.Sym().Str(m->name);
    if (m_vm.Sym().Str(m->owner->name) != "java/lang/invoke/MethodHandle" ||
        (name != "invokeExact" && name != "invoke"))
        return M::None;
    Symbol desc = CallSiteDescriptor(G.Method(), x.bci);
    std::string_view d = m_vm.Sym().Str(desc);
    constexpr std::string_view Segment = "Ljava/lang/foreign/MemorySegment;";
    std::vector<char> kinds;
    char ret = 0;
    for (usize i = 1; i < d.size();) {
        char k = d[i];
        if (k == ')') {
            std::string_view r = d.substr(i + 1);
            ret = r == Segment ? 'A' : r.size() == 1 && std::string_view("VZBSCIJFD").find(r[0]) != std::string_view::npos ? r[0] : 0;
            break;
        }
        if (d.substr(i).starts_with(Segment)) {
            kinds.push_back('A');
            i += Segment.size();
        } else if (std::string_view("ZBSCIJFD").find(k) != std::string_view::npos) {
            kinds.push_back(k);
            ++i;
        } else {
            return M::None;
        }
    }
    if (!ret || kinds.size() + 1 != G.OperandCount(v) || kinds.size() > 32)
        return M::None;
    bool segments = std::find(kinds.begin(), kinds.end(), 'A') != kinds.end() || ret == 'A';
    JClass* nativeJc = segments ? m_vm.U().Lookup("jdk/internal/foreign/NativeMemorySegmentImpl") : nullptr;
    JClass* sharedJc = segments ? m_vm.U().Lookup("jdk/internal/foreign/SharedSession") : nullptr;
    if (segments && (!nativeJc || !sharedJc))
        return M::None;
    InlineCache* cache = &m_caches.emplace_back();
    MV c = KS(cache, std::format("self:cache:{}", m_cacheCount++));
    MB fast = NewBlock(), slow = NewBlock(true), join = NewBlock();
    MV res = F.AddParam(join, Ty::I64);
    // The cache holds the handle plus one, so an empty cache never matches a null handle.
    MV h = Get(G.Operand(v, 0));
    Branch(Cmp(M::Cond::Ne, E(M::Op::Add, Ty::I64, {h, K(1)}), Ld(M::Mem::U64, Ty::I64, c, offsetof(DowncallCache, handle))),
           slow, fast);
    m_cur = fast;
    std::vector<MV> vals;
    if (segments) {
        RClass* nativeSeg = m_vm.Class(nativeJc);
        RClass* sharedSession = m_vm.Class(sharedJc);
        auto off = [&](std::string_view cls, std::string_view field) {
            return i64(m_vm.FieldOffset(m_vm.FindField(m_vm.U().Lookup(cls), field)));
        };
        i64 offScope = off("jdk/internal/foreign/AbstractMemorySegmentImpl", "scope");
        i64 offMin = off("jdk/internal/foreign/NativeMemorySegmentImpl", "min");
        i64 offState = off("jdk/internal/foreign/MemorySessionImpl", "state");
        i64 offOwner = off("jdk/internal/foreign/MemorySessionImpl", "owner");
        // A native segment of an open session this thread may use without acquiring it, else the general path.
        auto address = [&](MV s) {
            MB b1 = NewBlock(), b2 = NewBlock(), b3 = NewBlock(), b4 = NewBlock(), b5 = NewBlock(), b6 = NewBlock();
            Branch(Cmp(M::Cond::Eq, s, K(0)), slow, b1);
            m_cur = b1;
            Branch(Cmp(M::Cond::Ne, Ld(M::Mem::U64, Ty::I64, s, OffKlass), KClass(nativeSeg)), slow, b2);
            m_cur = b2;
            MV scope = Ld(M::Mem::U64, Ty::I64, s, offScope);
            Branch(Cmp(M::Cond::Eq, Ld(M::Mem::U64, Ty::I64, scope, OffKlass), KClass(sharedSession)), slow, b3);
            m_cur = b3;
            Branch(Cmp(M::Cond::Eq, Ld(M::Mem::I32, Ty::I32, scope, offState), K(-1, Ty::I32)), slow, b4);
            m_cur = b4;
            MV owner = Ld(M::Mem::U64, Ty::I64, scope, offOwner);
            Branch(Cmp(M::Cond::Eq, owner, K(0)), b6, b5);
            m_cur = b5;
            Branch(Cmp(M::Cond::Ne, owner, Ld(M::Mem::U64, Ty::I64, m_thread, OffJavaThread)), slow, b6);
            m_cur = b6;
            return Ld(M::Mem::U64, Ty::I64, s, offMin);
        };
        for (usize i = 0; i < kinds.size(); ++i) {
            H::ValueId o = G.Operand(v, u32(i + 1));
            vals.push_back(kinds[i] == 'A' ? address(Get(o)) : To64(G.V(o).type, Get(o)));
        }
    } else {
        for (usize i = 0; i < kinds.size(); ++i) {
            H::ValueId o = G.Operand(v, u32(i + 1));
            vals.push_back(To64(G.V(o).type, Get(o)));
        }
    }
    bool fp = ret == 'F' || ret == 'D';
    MV flags = Ld(M::Mem::U64, Ty::I64, c, offsetof(DowncallCache, flags));
    MB called = NewBlock();
    MV raw = F.AddParam(called, Ty::I64);
    // A critical function runs as a plain call; any other leaves Java the way a JNI native does.
    auto call = [&](MV fn, std::vector<MV> args) {
        MB plain = NewBlock(), safe = NewBlock();
        Branch(Cmp(M::Cond::Ne, E(M::Op::And, Ty::I64, {flags, K(DowncallCritical)}), K(0)), plain, safe);
        m_cur = plain;
        std::vector<MV> direct{fn};
        direct.insert(direct.end(), args.begin(), args.end());
        F.Jump(m_cur, called, {Tagged(F.EmitN(m_cur, M::Op::CallInd, Ty::I64, direct,
                                             M::CallXmmArgs | (fp ? M::CallFpResult : 0)))});
        m_cur = safe;
        std::vector<MV> entering{fn, E(M::Op::Add, Ty::I64, {m_thread, K(OffSavedRegs)})};
        entering.insert(entering.end(), args.begin(), args.end());
        i64 f = M::CallXmmArgs | M::CallEntersSafe | (fp ? M::CallFpResult : 0) |
                i64(u64(u32(i32(OffState - OffSavedRegs))) << 32);
        St(M::Mem::U8, m_thread, OffInNative, K(1, Ty::I32));
        MV r = Tagged(F.EmitN(m_cur, M::Op::CallInd, Ty::I64, entering, f));
        St(M::Mem::U8, m_thread, OffInNative, K(0, Ty::I32));
        St(M::Mem::U32, m_thread, OffState, K(i64(ThreadState::InJava), Ty::I32));
        E(M::Op::Fence, Ty::Void, {});
        MB wait = NewBlock(true), back = NewBlock();
        MV poll = m_pollAddr != M::None ? m_pollAddr : KS(m_vm.SafepointWord(), "vm:safepoint");
        Branch(Cmp(M::Cond::Ne, Ld(M::Mem::U32, Ty::I32, poll, 0), K(0, Ty::I32)), wait, back);
        m_cur = wait;
        Call(Fn(&HYield), Ty::I64, {m_thread});
        F.Jump(m_cur, back);
        m_cur = back;
        F.Jump(m_cur, called, {r});
    };
    if (!kinds.empty() && kinds[0] == 'A') {
        // A handle not bound to its symbol takes the function as its first argument.
        MB bound = NewBlock(), unbound = NewBlock(), named = NewBlock();
        Branch(Cmp(M::Cond::Ne, E(M::Op::And, Ty::I64, {flags, K(DowncallUnbound)}), K(0)), unbound, bound);
        m_cur = unbound;
        Branch(Cmp(M::Cond::Eq, vals[0], K(0)), slow, named);
        m_cur = named;
        call(vals[0], std::vector<MV>(vals.begin() + 1, vals.end()));
        m_cur = bound;
    }
    call(Ld(M::Mem::U64, Ty::I64, c, offsetof(DowncallCache, fn)), vals);
    m_cur = called;
    MV out = raw;
    if (ret == 'Z')
        out = E(M::Op::Shr, Ty::I64, {E(M::Op::Add, Ty::I64, {E(M::Op::And, Ty::I64, {raw, K(0xff)}), K(0xff)}), K(8)});
    else if (ret == 'A')
        out = Call(Fn(&HWrapAddress), Ty::I64, {m_thread, raw, c});
    else if (ret == 'V')
        out = K(0);
    F.Jump(m_cur, join, {out});
    m_cur = slow;
    MV area = StoreArgs(v, 0);
    F.Jump(m_cur, join,
           {Call(Fn(&HInvokeDowncall), Ty::I64,
                 {m_thread, KMethod(m), KId(desc.id, "symid:" + Str(desc)), area, K(G.OperandCount(v)), c})});
    m_cur = join;
    return res;
}

M::ValueId Lowering::CallJni(JMethod* m, H::ValueId v) {
    MV area = StoreArgs(v, 0);
    MV n = K(G.OperandCount(v));
    MV bind = Ld(M::Mem::U64, Ty::I64, KMethod(m), offsetof(JMethod, jni));
    MB check = NewBlock(), fast = NewBlock(), slow = NewBlock(true), join = NewBlock();
    MV res = F.AddParam(join, Ty::I64);
    Branch(Cmp(M::Cond::Eq, bind, K(0)), slow, check);
    m_cur = check;
    MV env = Ld(M::Mem::U64, Ty::I64, m_thread, OffJniEnv);
    Branch(Cmp(M::Cond::Eq, env, K(0)), slow, fast);
    m_cur = fast;
    std::vector<MV> args{Ld(M::Mem::U64, Ty::I64, bind, 0), E(M::Op::Add, Ty::I64, {m_thread, K(OffSavedRegs)}), env};
    if (m->IsStatic())
        args.push_back(Ld(M::Mem::U64, Ty::I64, bind, 8));
    for (u32 i = 0; i < G.OperandCount(v); ++i) {
        H::ValueId o = G.Operand(v, i);
        args.push_back(To64(G.V(o).type, Get(o)));
    }
    MV locals = Ld(M::Mem::U64, Ty::I64, m_thread, OffJniLocalsEnd);
    MV frames = Ld(M::Mem::U64, Ty::I64, m_thread, OffJniFramesEnd);
    bool fp = m->returnType == BasicType::Float || m->returnType == BasicType::Double;
    i64 flags = M::CallXmmArgs | M::CallEntersSafe | (fp ? M::CallFpResult : 0) |
                i64(u64(u32(i32(OffState - OffSavedRegs))) << 32);
    // JNI functions the native calls take the VM lock while it is set.
    St(M::Mem::U8, m_thread, OffInNative, K(1, Ty::I32));
    MV r = Tagged(F.EmitN(m_cur, M::Op::CallInd, Ty::I64, args, flags));
    St(M::Mem::U8, m_thread, OffInNative, K(0, Ty::I32));
    // Back to Java: the state store must be seen before the safepoint word is read.
    St(M::Mem::U32, m_thread, OffState, K(i64(ThreadState::InJava), Ty::I32));
    E(M::Op::Fence, Ty::Void, {});
    MB wait = NewBlock(true), back = NewBlock();
    MV poll = m_pollAddr != M::None ? m_pollAddr : KS(m_vm.SafepointWord(), "vm:safepoint");
    Branch(Cmp(M::Cond::Ne, Ld(M::Mem::U32, Ty::I32, poll, 0), K(0, Ty::I32)), wait, back);
    m_cur = wait;
    Call(Fn(&HYield), Ty::I64, {m_thread});
    F.Jump(m_cur, back);
    m_cur = back;
    St(M::Mem::U64, m_thread, OffJniLocalsEnd, locals);
    St(M::Mem::U64, m_thread, OffJniFramesEnd, frames);
    switch (m->returnType) {
    case BasicType::Object:
    case BasicType::Array: {
        // A weak global reference is its slot's address plus one.
        MB weak = NewBlock(true), strong = NewBlock(), done = NewBlock();
        MV obj = F.AddParam(done, Ty::I64);
        Branch(Cmp(M::Cond::Ne, E(M::Op::And, Ty::I64, {r, K(1)}), K(0)), weak, strong);
        m_cur = strong;
        F.Jump(m_cur, done, {r});
        m_cur = weak;
        F.Jump(m_cur, done, {Ld(M::Mem::U64, Ty::I64, r, -1)});
        m_cur = done;
        r = obj;
        break;
    }
    case BasicType::Boolean:
        // Any nonzero low byte is true.
        r = E(M::Op::Shr, Ty::I64, {E(M::Op::Add, Ty::I64, {E(M::Op::And, Ty::I64, {r, K(0xff)}), K(0xff)}), K(8)});
        break;
    default:
        break;
    }
    F.Jump(m_cur, join, {r});
    m_cur = slow;
    F.Jump(m_cur, join, {Call(Fn(&HInvoke), Ty::I64, {m_thread, KMethod(m), area, n})});
    m_cur = join;
    return res;
}

M::ValueId Lowering::StoreArgs(H::ValueId v, u32 first) {
    u32 n = G.OperandCount(v);
    for (u32 i = first; i < n; ++i) {
        H::ValueId o = G.Operand(v, i);
        St(M::Mem::U64, m_argArea, 8 * i64(i - first), To64(G.V(o).type, Get(o)));
    }
    return m_argArea;
}

// Bump-allocates bytes (an I64, a multiple of 8) inline, falling back to slow() for refills and collections.
M::ValueId Lowering::Allocate(MV bytes, RClass* klass, MV length, const std::function<MV()>& slow) {
    MV bump = m_bump != M::None ? m_bump : E(M::Op::Add, Ty::I64, {m_thread, K(OffTlab)});
    MB join = NewBlock(), fits = NewBlock(), fast = NewBlock(), slowB = NewBlock(true);
    MV r = F.AddParam(join, Ty::I64);
    MV top = Ld(M::Mem::U64, Ty::I64, bump, 0);
    MV newTop = E(M::Op::Add, Ty::I64, {top, bytes});
    Branch(Cmp(M::Cond::Above, newTop, Ld(M::Mem::U64, Ty::I64, bump, 8)), slowB, fits);
    m_cur = fits;
    F.Jump(m_cur, fast);
    m_cur = fast;
    St(M::Mem::U64, bump, 0, newTop);
    MV base = Ld(M::Mem::U64, Ty::I64, bump, 16);
    MV starts = Ld(M::Mem::U64, Ty::I64, bump, 24);
    MV bit = E(M::Op::Shr, Ty::I64, {E(M::Op::Sub, Ty::I64, {top, base}), K(3)});
    MV word = E(M::Op::Shr, Ty::I64, {bit, K(6)});
    MV mask = E(M::Op::Shl, Ty::I64, {K(1), bit});
    MV old = Ld(M::Mem::U64, Ty::I64, starts, 0, word, 8);
    St(M::Mem::U64, starts, 0, E(M::Op::Or, Ty::I64, {old, mask}), word, 8);
    St(M::Mem::U64, top, OffKlass, KClass(klass));
    if (length != M::None)
        St(M::Mem::U32, top, OffLength, length);
    F.Jump(m_cur, join, {top});
    m_cur = slowB;
    MV s = slow();
    CheckException();
    F.Jump(m_cur, join, {s});
    m_cur = join;
    return r;
}

void Lowering::Poll() {
    if (m_counter && !m_leaf)
        Count();
    MV word = Ld(M::Mem::U32, Ty::I32, m_pollAddr, 0);
    MV c = Cmp(M::Cond::Ne, word, K(0, Ty::I32));
    MB slow = NewBlock(true), cont = NewBlock();
    Branch(c, slow, cont);
    m_cur = slow;
    Call(Fn(&HYield), Ty::I64, {m_thread});
    F.Jump(m_cur, cont);
    m_cur = cont;
}

bool Lowering::LowerValue(H::ValueId v) {
    const H::Value& x = G.V(v);
    Ty ty = MirTy(x.type);
    auto op = [&](u32 i) { return Get(G.Operand(v, i)); };
    auto opType = [&](u32 i) { return G.V(G.Operand(v, i)).type; };
    MV r = M::None;
    switch (x.op) {
    case H::Op::Nop:
    case H::Op::Param:
        return true;
    case H::Op::Const: {
        switch (x.type) {
        case H::Type::Bool:
            r = K(i64(x.aux & 1), Ty::I32);
            break;
        case H::Type::I8:
            r = K(i64(i8(x.aux)), Ty::I32);
            break;
        case H::Type::U16:
            r = K(i64(u16(x.aux)), Ty::I32);
            break;
        case H::Type::I16:
            r = K(i64(i16(x.aux)), Ty::I32);
            break;
        case H::Type::I32:
            r = K(i64(i32(x.aux)), Ty::I32);
            break;
        case H::Type::F32:
            r = K(i64(u32(x.aux)), Ty::F32);
            break;
        case H::Type::F64:
            r = K(i64(x.aux), Ty::F64);
            break;
        default:
            r = K(i64(x.aux), Ty::I64);
            break;
        }
        break;
    }
    case H::Op::ConstNull:
        r = K(0);
        break;
    case H::Op::ConstString: {
        Object* s = m_vm.ConstantString(m_t, Symbol{u32(x.aux)});
        if (m_t.exception)
            return false;
        r = KS(s, "str:" + Str(Symbol{u32(x.aux)}));
        break;
    }
    case H::Op::ConstClass: {
        Object* mirror = m_vm.Mirror(m_t, m_vm.Class(x.Ptr<JClass>()));
        if (m_t.exception)
            return false;
        r = KS(mirror, "mirror:" + std::string(m_vm.Class(x.Ptr<JClass>())->Name()));
        break;
    }
    case H::Op::ConstMethodType:
    case H::Op::ConstMethodHandle:
        SetSite(x.bci);
        // A method type names its descriptor by symbol; a handle by its constant pool index.
        r = Call(Fn(&HResolveConstant), Ty::I64,
                 {m_thread, KMethod(G.Method()), K(i64(x.op)),
                  x.op == H::Op::ConstMethodType ? KId(i64(x.aux), "symid:" + Str(Symbol{u32(x.aux)})) : K(i64(x.aux))});
        CheckException();
        break;
    case H::Op::ConstDynamic:
        SetSite(x.bci);
        r = Call(Fn(&HResolveConstant), Ty::I64, {m_thread, KMethod(G.Method()), K(i64(x.op)), K(i64(x.aux))});
        CheckException();
        r = From64(x.type, r);
        break;
    case H::Op::ExceptionObject:
        r = Ld(M::Mem::U64, Ty::I64, m_thread, OffCaught);
        St(M::Mem::U64, m_thread, OffCaught, K(0));
        break;
    case H::Op::Add:
    case H::Op::Sub:
    case H::Op::Mul:
    case H::Op::Div:
    case H::Op::Rem:
    case H::Op::And:
    case H::Op::Or:
    case H::Op::Xor:
    case H::Op::Shl:
    case H::Op::Shr:
    case H::Op::UShr: {
        MV a = op(0), b = op(1);
        if (x.type == H::Type::F32 || x.type == H::Type::F64) {
            bool dbl = x.type == H::Type::F64;
            switch (x.op) {
            case H::Op::Add:
                r = E(M::Op::FAdd, ty, {a, b});
                break;
            case H::Op::Sub:
                r = E(M::Op::FSub, ty, {a, b});
                break;
            case H::Op::Mul:
                r = E(M::Op::FMul, ty, {a, b});
                break;
            case H::Op::Div:
                r = E(M::Op::FDiv, ty, {a, b});
                break;
            case H::Op::Rem: {
                Ty bits = dbl ? Ty::I64 : Ty::I32;
                MV ba = E(M::Op::FToBits, bits, {a}), bb = E(M::Op::FToBits, bits, {b});
                if (!dbl) {
                    ba = E(M::Op::ZExt32, Ty::I64, {ba});
                    bb = E(M::Op::ZExt32, Ty::I64, {bb});
                }
                MV res = Call(dbl ? Fn(&HFRem64) : Fn(&HFRem32), Ty::I64, {ba, bb});
                r = E(M::Op::BitsToF, ty, {res});
                break;
            }
            default:
                m_error = "float op";
                return false;
            }
            break;
        }
        if (x.type == H::Type::I32 || x.type == H::Type::I64) {
            M::Op mop;
            switch (x.op) {
            case H::Op::Add: mop = M::Op::Add; break;
            case H::Op::Sub: mop = M::Op::Sub; break;
            case H::Op::Mul: mop = M::Op::Mul; break;
            case H::Op::Div: mop = M::Op::SDiv; break;
            case H::Op::Rem: mop = M::Op::SRem; break;
            case H::Op::And: mop = M::Op::And; break;
            case H::Op::Or: mop = M::Op::Or; break;
            case H::Op::Xor: mop = M::Op::Xor; break;
            case H::Op::Shl: mop = M::Op::Shl; break;
            case H::Op::Shr: mop = M::Op::Sar; break;
            default: mop = M::Op::Shr; break;
            }
            r = E(mop, ty, {a, b});
            break;
        }
        // Sub-int arithmetic, as the interpreter defines it.
        M::Op mop = x.op == H::Op::And ? M::Op::And : x.op == H::Op::Or ? M::Op::Or : x.op == H::Op::Xor ? M::Op::Xor : M::Op::Add;
        r = Canon(x.type, E(mop, Ty::I32, {a, b}));
        break;
    }
    case H::Op::Neg:
        r = E(IsFloat(ty) ? M::Op::FNeg : M::Op::Neg, ty, {op(0)});
        break;
    case H::Op::LCmp: {
        MV a = op(0), b = op(1);
        r = E(M::Op::Sub, Ty::I32, {Cmp(M::Cond::Gt, a, b), Cmp(M::Cond::Lt, a, b)});
        break;
    }
    case H::Op::FCmpL:
    case H::Op::FCmpG: {
        MV a = op(0), b = op(1);
        MV diff = E(M::Op::Sub, Ty::I32, {FCmp(M::Cond::Gt, a, b), FCmp(M::Cond::Lt, a, b)});
        MV nan = FCmp(M::Cond::Unordered, a, b);
        r = E(M::Op::Select, Ty::I32, {nan, K(x.op == H::Op::FCmpL ? -1 : 1, Ty::I32), diff});
        break;
    }
    case H::Op::Compare:
    case H::Op::RefCompare: {
        H::Type sub = opType(0);
        H::Cond c = H::CompareCond(x.aux);
        if (sub == H::Type::F32 || sub == H::Type::F64) {
            r = FCmp(MirCond(c), op(0), op(1));
            if ((x.aux & H::CompareUnordered) && c != H::Cond::Ne)
                r = E(M::Op::Or, Ty::I32, {r, FCmp(M::Cond::Unordered, op(0), op(1))});
        } else if (sub == H::Type::Ref) {
            r = Cmp(c == H::Cond::Eq ? M::Cond::Eq : M::Cond::Ne, op(0), op(1));
        } else {
            r = Cmp(MirCond(c), op(0), op(1));
        }
        break;
    }
    case H::Op::Convert: {
        H::Type from = opType(0), to = x.type;
        MV a = op(0);
        if (H::IsInt(from) && H::IsInt(to)) {
            if (to == H::Type::I64)
                r = from == H::Type::I64 ? a : E(M::Op::SExt32, Ty::I64, {a});
            else
                r = Canon(to, from == H::Type::I64 ? E(M::Op::Trunc, Ty::I32, {a}) : a);
        } else if (H::IsInt(from)) {
            r = E(M::Op::IToF, ty, {a});
        } else if (H::IsInt(to)) {
            r = E(M::Op::FToI, to == H::Type::I64 ? Ty::I64 : Ty::I32, {a});
            if (to != H::Type::I64 && to != H::Type::I32)
                r = Canon(to, r);
        } else {
            r = from == to ? a : E(M::Op::FToF, ty, {a});
        }
        break;
    }
    case H::Op::Extend:
        r = ty == Ty::I64 && MirTy(opType(0)) != Ty::I64 ? E(M::Op::SExt32, Ty::I64, {op(0)}) : op(0);
        break;
    case H::Op::Narrow: {
        MV a = op(0);
        if (MirTy(opType(0)) == Ty::I64 && ty == Ty::I32)
            a = E(M::Op::Trunc, Ty::I32, {a});
        r = Canon(x.type, a);
        break;
    }
    case H::Op::Select:
        r = E(M::Op::Select, ty, {op(0), op(1), op(2)});
        break;
    case H::Op::Pi:
        r = op(0);
        break;
    case H::Op::NullCheck:
        r = op(0);
        Guard(Cmp(M::Cond::Eq, r, K(0)), ThrowBlock(ThrowKind::Null, M::None, M::None, x.bci));
        break;
    case H::Op::BoundsCheck: {
        MV arr = op(0), idx = op(1);
        MV len = Ld(M::Mem::I32, Ty::I32, arr, OffLength);
        Guard(Cmp(M::Cond::AboveEq, idx, len), ThrowBlock(ThrowKind::Bounds, idx, len, x.bci));
        r = idx;
        break;
    }
    case H::Op::Intrinsic:
    case H::Op::IntrinsicGuard:
        r = LowerIntrinsic(v);
        if (r == M::None)
            return false;
        break;
    case H::Op::DivZeroCheck: {
        r = op(0);
        Ty t = MirTy(opType(0));
        Guard(Cmp(M::Cond::Eq, r, K(0, t)), ThrowBlock(ThrowKind::DivZero, M::None, M::None, x.bci));
        break;
    }
    case H::Op::NegativeSizeCheck:
        r = op(0);
        Guard(Cmp(M::Cond::Lt, r, K(0, Ty::I32)), ThrowBlock(ThrowKind::NegativeSize, r, M::None, x.bci));
        break;
    case H::Op::CheckCast: {
        r = op(0);
        RClass* target = m_vm.Class(x.Ptr<JClass>());
        MB done = NewBlock(), check = NewBlock();
        Branch(Cmp(M::Cond::Eq, r, K(0)), done, check);
        m_cur = check;
        MV k = Ld(M::Mem::U64, Ty::I64, r, OffKlass);
        if (Vm::UsesDisplay(target)) {
            // The display entry at the target's depth is the target exactly when the cast succeeds.
            Check("depth:" + std::string(target->Name()), target->depth);
            MV entry = Ld(M::Mem::U64, Ty::I64, k, OffDisplay + i64(target->depth) * 8);
            Branch(Cmp(M::Cond::Ne, entry, KClass(target)), ThrowBlock(ThrowKind::ClassCast, r, KClass(target), x.bci),
                   done);
            m_cur = done;
            break;
        }
        if (target->ifaceIndex != ~0u) {
            Branch(Cmp(M::Cond::Eq, ImplementsBit(k, target), K(0, Ty::I32)),
                   ThrowBlock(ThrowKind::ClassCast, r, KClass(target), x.bci), done);
            m_cur = done;
            break;
        }
        MB cached = NewBlock(), slow = NewBlock();
        Branch(Cmp(M::Cond::Eq, k, KClass(target)), done, cached);
        m_cur = cached;
        Branch(Cmp(M::Cond::Eq, Ld(M::Mem::U64, Ty::I64, k, OffLastSuper), KClass(target)), done, slow);
        m_cur = slow;
        MV ok = Call(Fn(&HAssignable), Ty::I64, {m_thread, k, KClass(target)});
        MV bad = Cmp(M::Cond::Eq, E(M::Op::Trunc, Ty::I32, {ok}), K(0, Ty::I32));
        Branch(bad, ThrowBlock(ThrowKind::ClassCast, r, KClass(target), x.bci), done);
        m_cur = done;
        break;
    }
    case H::Op::ArrayStoreCheck: {
        MV arr = op(0), val = op(1);
        MB done = NewBlock(), check = NewBlock(), slow = NewBlock();
        Branch(Cmp(M::Cond::Eq, val, K(0)), done, check);
        m_cur = check;
        // Exact element class, Object[] (which takes anything) or the last supertype a check found: no call.
        MV comp = Ld(M::Mem::U64, Ty::I64, Ld(M::Mem::U64, Ty::I64, arr, OffKlass), OffComponent);
        MV vk = Ld(M::Mem::U64, Ty::I64, val, OffKlass);
        MB notExact = NewBlock(), notObject = NewBlock();
        Branch(Cmp(M::Cond::Eq, vk, comp), done, notExact);
        m_cur = notExact;
        Branch(Cmp(M::Cond::Eq, comp, KClass(m_vm.Class(m_vm.U().Object()))), done, notObject);
        m_cur = notObject;
        Branch(Cmp(M::Cond::Eq, Ld(M::Mem::U64, Ty::I64, vk, OffLastSuper), comp), done, slow);
        m_cur = slow;
        SetSite(x.bci);
        Call(Fn(&HArrayStoreCheck), Ty::I64, {m_thread, arr, val});
        CheckException();
        F.Jump(m_cur, done);
        m_cur = done;
        return true;
    }
    case H::Op::ClassInit: {
        RClass* c = m_vm.Class(x.Ptr<JClass>());
        // Image code runs in a later process, where the class may not be initialized yet.
        if (c->init == InitState::Initialized && !m_aot)
            return true;
        MV state = Ld(M::Mem::U8, Ty::I32, KClass(c), OffInit);
        MB slow = NewBlock(true), done = NewBlock();
        Branch(Cmp(M::Cond::Ne, state, K(i64(InitState::Initialized), Ty::I32)), slow, done);
        m_cur = slow;
        SetSite(x.bci);
        Call(Fn(&HInitClass), Ty::I64, {m_thread, KClass(c)});
        CheckException();
        F.Jump(m_cur, done);
        m_cur = done;
        return true;
    }
    case H::Op::LinkError: {
        SetSite(x.bci);
        Call(Fn(&HLinkError), Ty::I64, {m_thread, KId(i64(x.aux), "symid:" + Str(Symbol{u32(x.aux)}))});
        F.Jump(m_cur, ExitTarget());
        m_cur = NewBlock(); // unreachable remainder
        return true;
    }
    case H::Op::InstanceOf: {
        MV o = op(0);
        RClass* target = m_vm.Class(x.Ptr<JClass>());
        MB join = NewBlock(), check = NewBlock();
        r = F.AddParam(join, Ty::I32);
        MV zero = K(0, Ty::I32), one = K(1, Ty::I32);
        F.Branch(m_cur, Cmp(M::Cond::Eq, o, K(0)), join, check, {zero}, {});
        m_cur = check;
        MV k = Ld(M::Mem::U64, Ty::I64, o, OffKlass);
        if (Vm::UsesDisplay(target)) {
            Check("depth:" + std::string(target->Name()), target->depth);
            MV entry = Ld(M::Mem::U64, Ty::I64, k, OffDisplay + i64(target->depth) * 8);
            F.Jump(m_cur, join, {Cmp(M::Cond::Eq, entry, KClass(target))});
            m_cur = join;
            break;
        }
        if (target->ifaceIndex != ~0u) {
            F.Jump(m_cur, join, {ImplementsBit(k, target)});
            m_cur = join;
            break;
        }
        MB cached = NewBlock(), slow = NewBlock();
        F.Branch(m_cur, Cmp(M::Cond::Eq, k, KClass(target)), join, cached, {one}, {});
        m_cur = cached;
        F.Branch(m_cur, Cmp(M::Cond::Eq, Ld(M::Mem::U64, Ty::I64, k, OffLastSuper), KClass(target)), join, slow,
                 {one}, {});
        m_cur = slow;
        MV res = Call(Fn(&HAssignable), Ty::I64, {m_thread, k, KClass(target)});
        F.Jump(m_cur, join, {E(M::Op::Bool, Ty::I32, {E(M::Op::Trunc, Ty::I32, {res})})});
        m_cur = join;
        break;
    }
    case H::Op::ClassIs: {
        MV o = op(0);
        MV target = KClass(m_vm.Class(x.Ptr<JClass>()));
        if (G.StampOf(G.Operand(v, 0)).IsNonNull()) {
            r = Cmp(M::Cond::Eq, Ld(M::Mem::U64, Ty::I64, o, OffKlass), target);
            break;
        }
        MB join = NewBlock(), check = NewBlock();
        r = F.AddParam(join, Ty::I32);
        F.Branch(m_cur, Cmp(M::Cond::Eq, o, K(0)), join, check, {K(0, Ty::I32)}, {});
        m_cur = check;
        F.Jump(m_cur, join, {Cmp(M::Cond::Eq, Ld(M::Mem::U64, Ty::I64, o, OffKlass), target)});
        m_cur = join;
        break;
    }
    case H::Op::ArrayLength:
        r = Ld(M::Mem::I32, Ty::I32, op(0), OffLength);
        break;
    case H::Op::GetField: {
        u32 off = m_vm.FieldOffset(x.Ptr<JField>());
        Check("offset:" + FieldKey(x.Ptr<JField>()), off);
        r = Ld(LoadMem(x.type), ty, op(0), off);
        if (x.type == H::Type::Bool)
            r = E(M::Op::Bool, Ty::I32, {r});
        break;
    }
    case H::Op::PutField: {
        u32 off = m_vm.FieldOffset(x.Ptr<JField>());
        Check("offset:" + FieldKey(x.Ptr<JField>()), off);
        St(StoreMem(opType(1)), op(0), off, op(1));
        if (x.Ptr<JField>()->IsVolatile())
            E(M::Op::Fence, Ty::Void, {});
        return true;
    }
    case H::Op::GetStatic: {
        u8* addr = m_vm.StaticAddress(x.Ptr<JField>());
        r = Ld(LoadMem(x.type), ty, KS(addr, StaticSym(x.Ptr<JField>())), 0);
        if (x.type == H::Type::Bool)
            r = E(M::Op::Bool, Ty::I32, {r});
        break;
    }
    case H::Op::PutStatic: {
        u8* addr = m_vm.StaticAddress(x.Ptr<JField>());
        St(StoreMem(opType(0)), KS(addr, StaticSym(x.Ptr<JField>())), 0, op(0));
        if (x.Ptr<JField>()->IsVolatile())
            E(M::Op::Fence, Ty::Void, {});
        return true;
    }
    case H::Op::ArrayLoad: {
        H::ValueId hi = G.Operand(v, 1);
        u32 shift = TypeShift(x.type);
        if (G.V(hi).op == H::Op::Const) {
            r = Ld(LoadMem(x.type), ty, op(0), ArrayHeaderSize + (i64(u32(G.V(hi).aux)) << shift));
        } else {
            // I32 values are zero-extended in registers, and a checked index is non-negative.
            r = Ld(LoadMem(x.type), ty, op(0), ArrayHeaderSize, op(1), u8(1u << shift));
        }
        if (x.type == H::Type::Bool)
            r = E(M::Op::Bool, Ty::I32, {r});
        break;
    }
    case H::Op::Vector: {
        std::vector<MV> ops;
        for (u32 i = 0; i < G.OperandCount(v); ++i)
            ops.push_back(op(i));
        r = F.EmitN(m_cur, M::Op::Vec, ty, ops, i64(x.aux));
        break;
    }
    case H::Op::RawLoad: {
        H::Type mt = H::Type(x.aux);
        r = Ld(LoadMem(mt), ty, op(0), 0, op(1), 1);
        if (mt == H::Type::Bool)
            r = E(M::Op::Bool, Ty::I32, {r});
        break;
    }
    case H::Op::RawStore:
        St(StoreMem(H::Type(x.aux & 0xff)), op(0), 0, op(2), op(1), 1);
        if (x.aux & Opt::RawFence)
            E(M::Op::Fence, Ty::Void, {});
        return true;
    case H::Op::ProfileReceiver: {
        // The first two classes of the site are counted inline, the others by a call; a null receiver is not.
        auto* c = x.Ptr<SiteCache>();
        MV cache = K(Ptr(c));
        MB nonNull = NewBlock(), second = NewBlock(), slow = NewBlock(true), done = NewBlock();
        Profiling(done);
        Branch(Cmp(M::Cond::Eq, op(0), K(0)), done, nonNull);
        m_cur = nonNull;
        MV k = Ld(M::Mem::U64, Ty::I64, op(0), OffKlass);
        auto count = [&](i64 off) {
            St(M::Mem::U32, cache, off, E(M::Op::Add, Ty::I32, {Ld(M::Mem::U32, Ty::I32, cache, off), K(1, Ty::I32)}));
        };
        MB first = NewBlock();
        Branch(Cmp(M::Cond::Eq, Ld(M::Mem::U64, Ty::I64, cache, offsetof(SiteCache, seen)), k), first, second);
        m_cur = first;
        count(offsetof(SiteCache, hits));
        count(offsetof(SiteCache, count));
        F.Jump(m_cur, done);
        m_cur = second;
        MB hitSecond = NewBlock();
        Branch(Cmp(M::Cond::Eq, Ld(M::Mem::U64, Ty::I64, cache, offsetof(SiteCache, seen) + 8), k), hitSecond, slow);
        m_cur = hitSecond;
        count(offsetof(SiteCache, hits) + 4);
        count(offsetof(SiteCache, count));
        F.Jump(m_cur, done);
        m_cur = slow;
        // A megamorphic site has nothing left to learn.
        MB record = NewBlock(true);
        Branch(Cmp(M::Cond::Ne, Ld(M::Mem::U8, Ty::I32, cache, offsetof(SiteCache, mega)), K(0, Ty::I32)), done, record);
        m_cur = record;
        Call(Fn(&HProfileReceiver), Ty::I64, {cache, k});
        F.Jump(m_cur, done);
        m_cur = done;
        return true;
    }
    case H::Op::RawCas: {
        H::Type mt = H::Type(x.aux);
        bool wide = mt == H::Type::I64 || mt == H::Type::Ref;
        MV addr = E(M::Op::Add, Ty::I64, {op(0), op(1)});
        MV old = E(M::Op::Cas, wide ? Ty::I64 : Ty::I32, {addr, op(2), op(3)});
        r = Cmp(M::Cond::Eq, old, op(2));
        break;
    }
    case H::Op::VecLoad:
    case H::Op::VecStore: {
        // aux: the element type, and in bits 8 and up the lane the vector starts at past the index.
        H::Type et = H::Type(x.aux & 0xff);
        u32 shift = TypeShift(et);
        i64 disp = ArrayHeaderSize + (i64(x.aux >> 8) << shift);
        if (x.op == H::Op::VecLoad)
            r = Ld(M::Mem::V256, Ty::V256, op(0), disp, op(1), u8(1u << shift));
        else
            St(M::Mem::V256, op(0), disp, op(2), op(1), u8(1u << shift));
        if (x.op == H::Op::VecStore)
            return true;
        break;
    }
    case H::Op::ArrayStore: {
        H::Type et = H::Type(x.aux);
        H::ValueId hi = G.Operand(v, 1);
        u32 shift = TypeShift(et);
        if (G.V(hi).op == H::Op::Const) {
            St(StoreMem(et), op(0), ArrayHeaderSize + (i64(u32(G.V(hi).aux)) << shift), op(2));
        } else {
            St(StoreMem(et), op(0), ArrayHeaderSize, op(2), op(1), u8(1u << shift));
        }
        return true;
    }
    case H::Op::New: {
        RClass* c = m_vm.Class(x.Ptr<JClass>());
        SetSite(x.bci);
        if (c->jc->IsAbstract() || c->jc->IsInterface()) {
            Call(Fn(&HThrow), Ty::I64, {m_thread, K(i64(ThrowKind::Instantiation)), KClass(c), K(0)});
            F.Jump(m_cur, ExitTarget());
            m_cur = NewBlock();
            r = K(0);
            break;
        }
        u32 size = (c->instanceSize + 7) & ~7u;
        Check("size:" + std::string(c->Name()), c->instanceSize);
        if (size >= Heap::LargeObjectSize) {
            r = Call(Fn(&HNew), Ty::I64, {m_thread, KClass(c)});
            CheckException();
            break;
        }
        r = Allocate(K(size), c, M::None, [&] { return Call(Fn(&HNew), Ty::I64, {m_thread, KClass(c)}); });
        break;
    }
    case H::Op::Box: {
        Opt::BoxMethod box;
        if (!Opt::FindBox(m_vm.U(), x.Ptr<JMethod>(), box)) {
            m_error = "box";
            return false;
        }
        SetSite(x.bci);
        RClass* c = m_vm.Class(box.box);
        bool wide = opType(0) == H::Type::I64;
        Ty vt = wide ? Ty::I64 : Ty::I32;
        MV val = op(0);
        MB join = NewBlock(), below = NewBlock(), cached = NewBlock(), fresh = NewBlock();
        r = F.AddParam(join, Ty::I64);
        Branch(Cmp(M::Cond::Lt, val, K(box.low, vt)), fresh, below);
        m_cur = below;
        MV high = box.cacheHigh ? Ld(M::Mem::I32, Ty::I32, KS(m_vm.StaticAddress(box.cacheHigh), StaticSym(box.cacheHigh)), 0)
                                : K(box.high, vt);
        if (wide && box.cacheHigh)
            high = E(M::Op::SExt32, Ty::I64, {high});
        Branch(Cmp(M::Cond::Gt, val, high), fresh, cached);
        m_cur = cached;
        MV array = Ld(M::Mem::U64, Ty::I64, KS(m_vm.StaticAddress(box.cacheArray), StaticSym(box.cacheArray)), 0);
        MV index = E(M::Op::Sub, vt, {val, K(box.low, vt)}); // in [0, high - low]: non-negative and zero-extended
        F.Jump(m_cur, join, {Ld(M::Mem::U64, Ty::I64, array, ArrayHeaderSize, index, 8)});
        m_cur = fresh;
        u32 size = (c->instanceSize + 7) & ~7u;
        Check("size:" + std::string(c->Name()), c->instanceSize);
        MV o = Allocate(K(size), c, M::None, [&] { return Call(Fn(&HNew), Ty::I64, {m_thread, KClass(c)}); });
        u32 off = m_vm.FieldOffset(box.value);
        Check("offset:" + FieldKey(box.value), off);
        St(StoreMem(opType(0)), o, off, val);
        F.Jump(m_cur, join, {o});
        m_cur = join;
        break;
    }
    case H::Op::NewArray: {
        RClass* c = m_vm.Class(x.Ptr<JClass>());
        SetSite(x.bci);
        MV len = op(0);
        auto slow = [&] { return Call(Fn(&HNewArray), Ty::I64, {m_thread, KClass(c), E(M::Op::SExt32, Ty::I64, {len})}); };
        u32 maxLen = u32((Heap::LargeObjectSize - ArrayHeaderSize - 8) >> c->elemShift);
        // A constant length that fits picks the small path and its size here.
        if (const H::Value& lv = G.V(G.Operand(v, 0)); lv.op == H::Op::Const && i64(i32(lv.aux)) >= 0 &&
                                                        u32(i32(lv.aux)) <= maxLen) {
            i64 bytes = ((i64(u32(i32(lv.aux))) << c->elemShift) + ArrayHeaderSize + 7) & -8;
            r = Allocate(K(bytes), c, len, slow);
            break;
        }
        MB small = NewBlock(), big = NewBlock(true), done = NewBlock();
        r = F.AddParam(done, Ty::I64);
        Branch(Cmp(M::Cond::Above, len, K(maxLen, Ty::I32)), big, small);
        m_cur = big;
        MV rb = slow();
        CheckException();
        F.Jump(m_cur, done, {rb});
        m_cur = small;
        MV bytes = E(M::Op::Shl, Ty::I64, {E(M::Op::ZExt32, Ty::I64, {len}), K(c->elemShift)});
        bytes = E(M::Op::And, Ty::I64, {E(M::Op::Add, Ty::I64, {bytes, K(ArrayHeaderSize + 7)}), K(-8)});
        F.Jump(m_cur, done, {Allocate(bytes, c, len, slow)});
        m_cur = done;
        break;
    }
    case H::Op::NewMultiArray: {
        RClass* c = m_vm.Class(x.Ptr<JClass>());
        MV area = StoreArgs(v, 0);
        SetSite(x.bci);
        r = Call(Fn(&HNewMulti), Ty::I64, {m_thread, KClass(c), area, K(G.OperandCount(v))});
        CheckException();
        break;
    }
    case H::Op::InvokeStatic:
    case H::Op::InvokeSpecial:
    case H::Op::InvokeVirtual:
    case H::Op::InvokeInterface:
    case H::Op::InvokeDynamic:
    case H::Op::InvokeHandle: {
        auto* m = x.Ptr<JMethod>();
        MV n = K(G.OperandCount(v));
        SetSite(x.bci);
        MV res;
        u32 vslot = Vm::NoSlot, islot = Vm::NoSlot;
        if (x.op == H::Op::InvokeVirtual || x.op == H::Op::InvokeInterface) {
            m_vm.Class(m->owner);
            vslot = m_vm.VSlot(m);
            islot = m_vm.ISlot(m);
        }
        if (vslot != Vm::NoSlot || islot != Vm::NoSlot) {
            // Megamorphic dispatch through the receiver's vtable or itable, then the compiled-entry table.
            MV recv = Get(G.Operand(v, 0));
            MB join = NewBlock(), check = NewBlock();
            res = F.AddParam(join, Ty::I64);
            // Every method a vtable or itable holds has a call slot, so a found target is always callable: only a
            // null receiver or an itable without the interface leaves the fast path.
            Branch(Cmp(M::Cond::Eq, recv, K(0)), ThrowBlock(ThrowKind::Null, M::None, M::None, x.bci), check);
            m_cur = check;
            MV k = Ld(M::Mem::U64, Ty::I64, recv, OffKlass);
            // Both tables hold call slots: the entry is one load away.
            auto callSlot = [&](MV slot) {
                MV e = Ld(M::Mem::U64, Ty::I64, slot, 0);
                F.Jump(m_cur, join, {Tagged(F.EmitN(m_cur, M::Op::CallInd, Ty::I64, EntryArgs(e, v)))});
            };
            if (vslot != Vm::NoSlot) {
                Check("vslot:" + MethodKey(m), vslot);
                MV vc = Ld(M::Mem::U64, Ty::I64, k, OffVcalls);
                callSlot(Ld(M::Mem::U64, Ty::I64, vc, i64(vslot) * 8));
                m_cur = join;
            } else {
                InlineCache* cache = &m_caches.emplace_back();
                MB found = NewBlock(), have = NewBlock(), slow = NewBlock(true);
                MV target = F.AddParam(found, Ty::I64);
                Check("islot:" + MethodKey(m), islot);
                MB head = NewBlock(), hit = NewBlock(), miss = NewBlock(), next = NewBlock();
                MV first = Ld(M::Mem::U64, Ty::I64, k, OffItable);
                MV p = F.AddParam(head, Ty::I64);
                F.Jump(m_cur, head, {first});
                m_cur = head;
                MV iface = Ld(M::Mem::U64, Ty::I64, p, 0);
                Branch(Cmp(M::Cond::Eq, iface, KClass(m_vm.Class(m->owner))), hit, miss);
                m_cur = miss;
                Branch(Cmp(M::Cond::Eq, iface, K(0)), slow, next);
                m_cur = next;
                F.Jump(m_cur, head, {E(M::Op::Add, Ty::I64, {p, K(i64(sizeof(RClass::ItableEntry)))})});
                m_cur = hit;
                MV calls = Ld(M::Mem::U64, Ty::I64, p, offsetof(RClass::ItableEntry, calls));
                F.Jump(m_cur, found, {Ld(M::Mem::U64, Ty::I64, calls, i64(islot) * 8)});
                // An abstract target has no slot: the slow path throws.
                m_cur = found;
                Branch(Cmp(M::Cond::Eq, target, K(0)), slow, have);
                m_cur = have;
                callSlot(target);
                m_cur = slow;
                MV c = KS(cache, std::format("self:cache:{}", m_cacheCount++));
                MV area = StoreArgs(v, 0);
                F.Jump(m_cur, join, {Call(Fn(&HInvokeVirtual), Ty::I64, {m_thread, KMethod(m), area, n, c})});
                m_cur = join;
            }
        } else if (x.op == H::Op::InvokeVirtual || x.op == H::Op::InvokeInterface) {
            InlineCache* cache = &m_caches.emplace_back();
            MV recv = Get(G.Operand(v, 0));
            MB join = NewBlock(), check = NewBlock(), second = NewBlock(), hit0 = NewBlock(), hit1 = NewBlock();
            MB found = NewBlock(), fast = NewBlock(), slow = NewBlock();
            res = F.AddParam(join, Ty::I64);
            MV e = F.AddParam(found, Ty::I64);
            Branch(Cmp(M::Cond::Eq, recv, K(0)), slow, check);
            m_cur = check;
            MV k = Ld(M::Mem::U64, Ty::I64, recv, OffKlass);
            MV c = KS(cache, std::format("self:cache:{}", m_cacheCount++));
            Branch(Cmp(M::Cond::Eq, k, Ld(M::Mem::U64, Ty::I64, c, offsetof(InlineCache, klass))), hit0, second);
            m_cur = second;
            Branch(Cmp(M::Cond::Eq, k, Ld(M::Mem::U64, Ty::I64, c, offsetof(InlineCache, klass) + 8)), hit1, slow);
            m_cur = hit0;
            F.Jump(m_cur, found, {Ld(M::Mem::U64, Ty::I64, c, offsetof(InlineCache, entry))});
            m_cur = hit1;
            F.Jump(m_cur, found, {Ld(M::Mem::U64, Ty::I64, c, offsetof(InlineCache, entry) + 8)});
            m_cur = found;
            Branch(Cmp(M::Cond::Eq, e, K(0)), slow, fast);
            m_cur = fast;
            F.Jump(m_cur, join, {Tagged(F.EmitN(m_cur, M::Op::CallInd, Ty::I64, EntryArgs(e, v)))});
            m_cur = slow;
            MV area = StoreArgs(v, 0);
            F.Jump(m_cur, join, {Call(Fn(&HInvokeVirtual), Ty::I64, {m_thread, KMethod(m), area, n, c})});
            m_cur = join;
        } else if (x.op == H::Op::InvokeHandle && (res = DowncallSite(v, m)) != M::None) {
        } else if (x.op == H::Op::InvokeHandle) {
            Symbol desc = CallSiteDescriptor(G.Method(), x.bci);
            MV area = StoreArgs(v, 0);
            res = Call(Fn(&HInvokeHandle), Ty::I64,
                       {m_thread, KMethod(m), KId(desc.id, "symid:" + Str(desc)), area, n});
        } else if (Opt::Kernel kernel; x.op == H::Op::InvokeStatic && Opt::FindKernel(m_vm.U(), m, kernel)) {
            std::vector<MV> args;
            for (u32 i = 0; i < G.OperandCount(v); ++i)
                args.push_back(Get(G.Operand(v, i)));
            res = Call(KernelFn(kernel), Ty::I64, args);
        } else if (u32 shift; x.op == H::Op::InvokeStatic && PrimitiveArrayCopy(v, m, shift)) {
            // System.arraycopy between primitive arrays of one type: checks inline, then a plain memmove; the
            // native runs only to throw.
            MV src = Get(G.Operand(v, 0)), sp = Get(G.Operand(v, 1)), dst = Get(G.Operand(v, 2));
            MV dp = Get(G.Operand(v, 3)), len = Get(G.Operand(v, 4));
            MB slow = NewBlock(true), c1 = NewBlock(), c2 = NewBlock(), c3 = NewBlock(), c4 = NewBlock();
            MB fast = NewBlock(), join = NewBlock();
            Branch(Cmp(M::Cond::Eq, src, K(0)), slow, c1);
            m_cur = c1;
            Branch(Cmp(M::Cond::Eq, dst, K(0)), slow, c2);
            m_cur = c2;
            MV any = E(M::Op::Or, Ty::I32, {E(M::Op::Or, Ty::I32, {sp, dp}), len});
            Branch(Cmp(M::Cond::Lt, any, K(0, Ty::I32)), slow, c3);
            m_cur = c3;
            auto wide = [&](MV a) { return E(M::Op::ZExt32, Ty::I64, {a}); };
            MV n = wide(len);
            MV srcEnd = E(M::Op::Add, Ty::I64, {wide(sp), n});
            Branch(Cmp(M::Cond::Above, srcEnd, wide(Ld(M::Mem::U32, Ty::I32, src, OffLength))), slow, c4);
            m_cur = c4;
            MV dstEnd = E(M::Op::Add, Ty::I64, {wide(dp), n});
            Branch(Cmp(M::Cond::Above, dstEnd, wide(Ld(M::Mem::U32, Ty::I32, dst, OffLength))), slow, fast);
            m_cur = fast;
            auto at = [&](MV arr, MV index) {
                MV off = E(M::Op::Shl, Ty::I64, {wide(index), K(shift)});
                return E(M::Op::Add, Ty::I64, {E(M::Op::Add, Ty::I64, {arr, off}), K(ArrayHeaderSize)});
            };
            MV bytes = E(M::Op::Shl, Ty::I64, {n, K(shift)});
            MV d = at(dst, dp), sa = at(src, sp);
            // Up to 16 bytes inline: two overlapping loads from each end, both loaded before either is stored.
            MB small = NewBlock(), big = NewBlock(true), w8 = NewBlock(), lt8 = NewBlock(), w4 = NewBlock();
            MB lt4 = NewBlock(), w1 = NewBlock();
            Branch(Cmp(M::Cond::Above, bytes, K(16)), big, small);
            m_cur = big;
            Call(Fn(&HMemMove), Ty::I64, {d, sa, bytes});
            F.Jump(m_cur, join, {});
            m_cur = small;
            Branch(Cmp(M::Cond::AboveEq, bytes, K(8)), w8, lt8);
            auto pair = [&](M::Mem mem, Ty t, i64 width) {
                MV tailOff = E(M::Op::Sub, Ty::I64, {bytes, K(width)});
                MV a0 = Ld(mem, t, sa, 0);
                MV a1 = Ld(mem, t, sa, 0, tailOff, 1);
                St(mem, d, 0, a0);
                St(mem, d, 0, a1, tailOff, 1);
                F.Jump(m_cur, join, {});
            };
            m_cur = w8;
            pair(M::Mem::U64, Ty::I64, 8);
            m_cur = lt8;
            Branch(Cmp(M::Cond::AboveEq, bytes, K(4)), w4, lt4);
            m_cur = w4;
            pair(M::Mem::U32, Ty::I32, 4);
            m_cur = lt4;
            Branch(Cmp(M::Cond::Eq, bytes, K(0)), join, w1);
            m_cur = w1;
            {
                // One to three bytes: the first, the middle and the last cover them all.
                MV last = E(M::Op::Sub, Ty::I64, {bytes, K(1)});
                MV mid = E(M::Op::Shr, Ty::I64, {bytes, K(1)});
                MV b0 = Ld(M::Mem::U8, Ty::I32, sa, 0);
                MV b1 = Ld(M::Mem::U8, Ty::I32, sa, 0, mid, 1);
                MV b2 = Ld(M::Mem::U8, Ty::I32, sa, 0, last, 1);
                St(M::Mem::U8, d, 0, b0);
                St(M::Mem::U8, d, 0, b1, mid, 1);
                St(M::Mem::U8, d, 0, b2, last, 1);
                F.Jump(m_cur, join, {});
            }
            m_cur = slow;
            MV area = StoreArgs(v, 0);
            CallNative(m, area);
            CheckException();
            F.Jump(m_cur, join, {});
            m_cur = join;
            res = K(0);
        } else if (m_vm.Native().Find(m)) {
            MV area = StoreArgs(v, 0);
            res = CallNative(m, area);
        } else if (DirectJni(m, v)) {
            res = CallJni(m, v);
        } else if (m->IsNative() || m->IsAbstract() || m->id >= Jit::TableSize) {
            MV area = StoreArgs(v, 0);
            res = Call(Fn(&HInvoke), Ty::I64, {m_thread, KMethod(m), area, n});
        } else if (m == G.Method()) {
            // Recursion enters this code directly.
            std::vector<MV> args = EntryArgs(M::None, v);
            args.erase(args.begin());
            res = Tagged(F.EmitN(m_cur, M::Op::Call, Ty::I64, args, M::SelfCall));
        } else if (m->clone) {
            // A specialized copy: only images have them, each called through its own cell.
            MV e = Ld(M::Mem::U64, Ty::I64, KS(nullptr, std::format("copy:{}#{}", MethodKey(m), m->clone)), 0);
            res = Tagged(F.EmitN(m_cur, M::Op::CallInd, Ty::I64, EntryArgs(e, v)));
        } else {
            JitEntry* slot = m_vm.Interp().GetJit().CallSlot(m);
            MV e = Ld(M::Mem::U64, Ty::I64, KS(slot, "slot:" + MethodKey(m)), 0);
            res = Tagged(F.EmitN(m_cur, M::Op::CallInd, Ty::I64, EntryArgs(e, v)));
        }
        CheckException();
        if (x.type != H::Type::Void)
            r = From64(x.type, res);
        break;
    }
    case H::Op::MonitorEnter: {
        MV o = op(0);
        Guard(Cmp(M::Cond::Eq, o, K(0)), ThrowBlock(ThrowKind::Null, M::None, M::None, x.bci));
        SetSite(x.bci);
        // Thin lock fast path: an unlocked word without a hash takes this thread's index in one CAS.
        MV f = Ld(M::Mem::U32, Ty::I32, o, OffFlags);
        MB fast = NewBlock(), slow = NewBlock(true), done = NewBlock();
        Branch(Cmp(M::Cond::Eq, E(M::Op::And, Ty::I32, {f, K(i64(LockWordMask), Ty::I32)}), K(0, Ty::I32)), fast, slow);
        m_cur = fast;
        MV old = E(M::Op::Cas, Ty::I32, {E(M::Op::Add, Ty::I64, {o, K(OffFlags)}), f, E(M::Op::Or, Ty::I32, {f, LockId()})});
        Branch(Cmp(M::Cond::Eq, old, f), done, slow);
        m_cur = slow;
        Call(Fn(&HMonitorEnter), Ty::I64, {m_thread, o});
        F.Jump(m_cur, done);
        m_cur = done;
        return true;
    }
    case H::Op::MonitorExit: {
        MV o = op(0);
        SetSite(x.bci);
        // A thin lock this thread holds once goes back to unlocked in one CAS.
        MV f = Ld(M::Mem::U32, Ty::I32, o, OffFlags);
        MB fast = NewBlock(), slow = NewBlock(true), done = NewBlock();
        Branch(Cmp(M::Cond::Eq, E(M::Op::And, Ty::I32, {f, K(i64(LockWordMask), Ty::I32)}), LockId()), fast, slow);
        m_cur = fast;
        MV old = E(M::Op::Cas, Ty::I32,
                   {E(M::Op::Add, Ty::I64, {o, K(OffFlags)}), f, E(M::Op::And, Ty::I32, {f, K(i64(~LockWordMask), Ty::I32)})});
        Branch(Cmp(M::Cond::Eq, old, f), done, slow);
        m_cur = slow;
        Call(Fn(&HMonitorExit), Ty::I64, {m_thread, o});
        CheckException();
        F.Jump(m_cur, done);
        m_cur = done;
        return true;
    }
    default:
        m_error = std::format("unsupported HIR op {}", H::OpName(x.op));
        return false;
    }
    if (v < m_map.size())
        m_map[v] = r;
    return true;
}

Lowering::MV Lowering::FRound(Ty ty, MV a, u32 mode) {
    if (R6::Target().sse41)
        return E(M::Op::FRound, ty, {a}, mode);
    bool dbl = ty == Ty::F64;
    MV bits = E(M::Op::FToBits, dbl ? Ty::I64 : Ty::I32, {a});
    if (!dbl)
        bits = E(M::Op::ZExt32, Ty::I64, {bits});
    return E(M::Op::BitsToF, ty, {Call(dbl ? Fn(&HRound64) : Fn(&HRound32), Ty::I64, {bits, K(mode)})});
}

// SWAR population count for targets without POPCNT.
Lowering::MV Lowering::Popcount(Ty ty, MV a) {
    if (R6::Target().popcnt)
        return E(M::Op::Popcnt, Ty::I32, {a});
    bool w = ty == Ty::I64;
    auto k = [&](u64 c) { return K(w ? i64(c) : i64(u32(c)), ty); };
    MV x = E(M::Op::Sub, ty, {a, E(M::Op::And, ty, {E(M::Op::Shr, ty, {a, K(1, Ty::I32)}), k(0x5555555555555555ull)})});
    x = E(M::Op::Add, ty, {E(M::Op::And, ty, {x, k(0x3333333333333333ull)}),
                           E(M::Op::And, ty, {E(M::Op::Shr, ty, {x, K(2, Ty::I32)}), k(0x3333333333333333ull)})});
    x = E(M::Op::And, ty, {E(M::Op::Add, ty, {x, E(M::Op::Shr, ty, {x, K(4, Ty::I32)})}), k(0x0f0f0f0f0f0f0f0full)});
    x = E(M::Op::Shr, ty, {E(M::Op::Mul, ty, {x, k(0x0101010101010101ull)}), K(w ? 56 : 24, Ty::I32)});
    return w ? E(M::Op::Trunc, Ty::I32, {x}) : x;
}

// |a| as float, through its bits.
Lowering::MV Lowering::FAbsBits(Ty ty, MV a) {
    if (ty == Ty::F64)
        return E(M::Op::BitsToF, Ty::F64, {E(M::Op::And, Ty::I64, {E(M::Op::FToBits, Ty::I64, {a}), K(INT64_MAX)})});
    MV bits = E(M::Op::And, Ty::I32, {E(M::Op::FToBits, Ty::I32, {a}), K(INT32_MAX, Ty::I32)});
    return E(M::Op::BitsToF, Ty::F32, {E(M::Op::ZExt32, Ty::I64, {bits})});
}

Lowering::MV Lowering::LowerIntrinsic(H::ValueId v) {
    using enum Opt::Intrinsic;
    const H::Value& x = G.V(v);
    auto id = Opt::Intrinsic(x.aux);
    auto op = [&](u32 i) { return Get(G.Operand(v, i)); };
    auto ity = [&](u32 i) { return MirTy(G.V(G.Operand(v, i)).type); };
    MV a = G.OperandCount(v) > 0 ? op(0) : M::None;
    MV b = G.OperandCount(v) > 1 ? op(1) : M::None;
    Ty t = G.OperandCount(v) > 0 ? ity(0) : Ty::I32;
    bool w = t == Ty::I64;
    auto zero = [&] { return K(0, t); };
    auto overflow = [&](MV failed) { Guard(failed, ThrowBlock(ThrowKind::Overflow, K(w ? 1 : 0), M::None, x.bci)); };
    auto divZero = [&] { Guard(Cmp(M::Cond::Eq, b, zero()), ThrowBlock(ThrowKind::DivZero, M::None, M::None, x.bci)); };
    auto sel = [&](Ty ty, MV c, MV p, MV q) { return E(M::Op::Select, ty, {c, p, q}); };
    auto signOf = [&](MV p, MV q) { return E(M::Op::Sub, Ty::I32, {Cmp(M::Cond::Gt, p, q), Cmp(M::Cond::Lt, p, q)}); };
    auto canonBits = [&](Ty ft, MV f) {
        Ty bt = ft == Ty::F64 ? Ty::I64 : Ty::I32;
        MV raw = E(M::Op::FToBits, bt, {f});
        return sel(bt, FCmp(M::Cond::Unordered, f, f), K(ft == Ty::F64 ? 0x7ff8000000000000ll : 0x7fc00000, bt), raw);
    };
    switch (id) {
    case AbsI:
    case AbsL:
        return sel(t, Cmp(M::Cond::Lt, a, zero()), E(M::Op::Neg, t, {a}), a);
    case AbsF:
    case AbsD:
        return FAbsBits(t, a);
    case MinI:
    case MinL:
        return sel(t, Cmp(M::Cond::Lt, a, b), a, b);
    case MaxI:
    case MaxL:
        return sel(t, Cmp(M::Cond::Gt, a, b), a, b);
    case MinF:
    case MinD:
        return E(M::Op::FMin, t, {a, b});
    case MaxF:
    case MaxD:
        return E(M::Op::FMax, t, {a, b});
    case SqrtD:
        return E(M::Op::FSqrt, Ty::F64, {a});
    case FloorD:
        return FRound(Ty::F64, a, 1);
    case CeilD:
        return FRound(Ty::F64, a, 2);
    case RintD:
        return FRound(Ty::F64, a, 0);
    case RoundF:
    case RoundD: {
        // Ties toward positive infinity: floor(a) + (a - floor(a) >= 0.5). The difference is exact.
        bool dbl = id == RoundD;
        MV f = FRound(t, a, 1);
        MV half = K(dbl ? i64(std::bit_cast<u64>(0.5)) : i64(std::bit_cast<u32>(0.5f)), t);
        MV up = FCmp(M::Cond::Ge, E(M::Op::FSub, t, {a, f}), half);
        Ty rt = dbl ? Ty::I64 : Ty::I32;
        MV i = E(M::Op::FToI, rt, {f});
        return E(M::Op::Add, rt, {i, dbl ? E(M::Op::ZExt32, Ty::I64, {up}) : up});
    }
    case FmaF:
    case FmaD: {
        if (R6::Target().fma)
            return E(M::Op::FFma, t, {a, b, op(2)});
        bool dbl = id == FmaD;
        auto bits = [&](MV f) {
            MV r = E(M::Op::FToBits, dbl ? Ty::I64 : Ty::I32, {f});
            return dbl ? r : E(M::Op::ZExt32, Ty::I64, {r});
        };
        MV r = Call(dbl ? Fn(&HFma64) : Fn(&HFma32), Ty::I64, {bits(a), bits(b), bits(op(2))});
        return E(M::Op::BitsToF, t, {r});
    }
    case SignumF:
    case SignumD: {
        bool dbl = id == SignumD;
        Ty bt = dbl ? Ty::I64 : Ty::I32;
        MV sign = E(M::Op::And, bt, {E(M::Op::FToBits, bt, {a}), K(dbl ? INT64_MIN : i64(i32(0x80000000u)), bt)});
        MV one = E(M::Op::Or, bt, {sign, K(dbl ? i64(std::bit_cast<u64>(1.0)) : i64(std::bit_cast<u32>(1.0f)), bt)});
        MV f = E(M::Op::BitsToF, t, {dbl ? one : E(M::Op::ZExt32, Ty::I64, {one})});
        return sel(t, FCmp(M::Cond::Gt, FAbsBits(t, a), K(0, t)), f, a);
    }
    case CopySignF:
    case CopySignD: {
        bool dbl = id == CopySignD;
        Ty bt = dbl ? Ty::I64 : Ty::I32;
        i64 sm = dbl ? INT64_MIN : i64(i32(0x80000000u));
        MV mag = E(M::Op::And, bt, {E(M::Op::FToBits, bt, {a}), K(~sm, bt)});
        MV sg = E(M::Op::And, bt, {E(M::Op::FToBits, bt, {b}), K(sm, bt)});
        MV r = E(M::Op::Or, bt, {mag, sg});
        return E(M::Op::BitsToF, t, {dbl ? r : E(M::Op::ZExt32, Ty::I64, {r})});
    }
    case MulHighL:
        return E(M::Op::MulHigh, Ty::I64, {a, b});
    case UMulHighL:
        return E(M::Op::UMulHigh, Ty::I64, {a, b});
    case AddExactI:
    case AddExactL: {
        MV r = E(M::Op::Add, t, {a, b});
        overflow(Cmp(M::Cond::Lt, E(M::Op::And, t, {E(M::Op::Xor, t, {a, r}), E(M::Op::Xor, t, {b, r})}), zero()));
        return r;
    }
    case SubExactI:
    case SubExactL: {
        MV r = E(M::Op::Sub, t, {a, b});
        overflow(Cmp(M::Cond::Lt, E(M::Op::And, t, {E(M::Op::Xor, t, {a, b}), E(M::Op::Xor, t, {a, r})}), zero()));
        return r;
    }
    case MulExactI: {
        MV p = E(M::Op::Mul, Ty::I64, {E(M::Op::SExt32, Ty::I64, {a}), E(M::Op::SExt32, Ty::I64, {b})});
        MV r = E(M::Op::Trunc, Ty::I32, {p});
        overflow(Cmp(M::Cond::Ne, E(M::Op::SExt32, Ty::I64, {r}), p));
        return r;
    }
    case MulExactL: {
        MV lo = E(M::Op::Mul, Ty::I64, {a, b});
        MV hi = E(M::Op::MulHigh, Ty::I64, {a, b});
        overflow(Cmp(M::Cond::Ne, hi, E(M::Op::Sar, Ty::I64, {lo, K(63, Ty::I32)})));
        return lo;
    }
    case NegExactI:
    case NegExactL:
        overflow(Cmp(M::Cond::Eq, a, K(w ? INT64_MIN : INT32_MIN, t)));
        return E(M::Op::Neg, t, {a});
    case AbsExactI:
    case AbsExactL:
        Guard(Cmp(M::Cond::Eq, a, K(w ? INT64_MIN : INT32_MIN, t)),
              ThrowBlock(ThrowKind::Overflow, K(w ? 3 : 2), M::None, x.bci));
        return sel(t, Cmp(M::Cond::Lt, a, zero()), E(M::Op::Neg, t, {a}), a);
    case IncExactI:
    case IncExactL:
        overflow(Cmp(M::Cond::Eq, a, K(w ? INT64_MAX : INT32_MAX, t)));
        return E(M::Op::Add, t, {a, K(1, t)});
    case DecExactI:
    case DecExactL:
        overflow(Cmp(M::Cond::Eq, a, K(w ? INT64_MIN : INT32_MIN, t)));
        return E(M::Op::Sub, t, {a, K(1, t)});
    case ToIntExact: {
        MV r = E(M::Op::Trunc, Ty::I32, {a});
        Guard(Cmp(M::Cond::Ne, E(M::Op::SExt32, Ty::I64, {r}), a),
              ThrowBlock(ThrowKind::Overflow, K(0), M::None, x.bci));
        return r;
    }
    case FloorDivI:
    case FloorDivL: {
        divZero();
        MV q = E(M::Op::SDiv, t, {a, b});
        MV rem = E(M::Op::Sub, t, {a, E(M::Op::Mul, t, {q, b})});
        MV adjust = E(M::Op::And, Ty::I32, {Cmp(M::Cond::Ne, rem, zero()),
                                            Cmp(M::Cond::Lt, E(M::Op::Xor, t, {a, b}), zero())});
        return E(M::Op::Sub, t, {q, w ? E(M::Op::ZExt32, Ty::I64, {adjust}) : adjust});
    }
    case FloorModI:
    case FloorModL: {
        divZero();
        MV rem = E(M::Op::SRem, t, {a, b});
        MV adjust = E(M::Op::And, Ty::I32, {Cmp(M::Cond::Ne, rem, zero()),
                                            Cmp(M::Cond::Lt, E(M::Op::Xor, t, {rem, b}), zero())});
        return sel(t, adjust, E(M::Op::Add, t, {rem, b}), rem);
    }
    case BitCountI:
    case BitCountL:
        return Popcount(t, a);
    case NlzI:
    case NlzL:
        return E(M::Op::Clz, Ty::I32, {a});
    case NtzI:
    case NtzL:
        return E(M::Op::Ctz, Ty::I32, {a});
    case RotlI:
    case RotlL:
        return E(M::Op::Rotl, t, {a, b});
    case RotrI:
    case RotrL:
        return E(M::Op::Rotr, t, {a, b});
    case ReverseBytesI:
    case ReverseBytesL:
        return E(M::Op::Bswap, t, {a});
    case ReverseBytesS:
        return E(M::Op::Sar, Ty::I32, {E(M::Op::Bswap, Ty::I32, {a}), K(16, Ty::I32)});
    case ReverseBytesC:
        return E(M::Op::Shr, Ty::I32, {E(M::Op::Bswap, Ty::I32, {a}), K(16, Ty::I32)});
    case HighestOneBitI:
    case HighestOneBitL: {
        MV top = E(M::Op::Shr, t, {K(w ? INT64_MIN : i64(u32(0x80000000u)), t), E(M::Op::Clz, Ty::I32, {a})});
        return sel(t, Cmp(M::Cond::Eq, a, zero()), zero(), top);
    }
    case LowestOneBitI:
    case LowestOneBitL:
        return E(M::Op::And, t, {a, E(M::Op::Neg, t, {a})});
    case SignumI:
    case SignumL:
        return signOf(a, zero());
    case CompareI:
    case CompareL:
        return signOf(a, b);
    case CompareUnsignedI:
    case CompareUnsignedL:
        return E(M::Op::Sub, Ty::I32, {Cmp(M::Cond::Above, a, b), Cmp(M::Cond::Below, a, b)});
    case DivideUnsignedI:
    case DivideUnsignedL:
        divZero();
        return E(M::Op::UDiv, t, {a, b});
    case RemainderUnsignedI:
    case RemainderUnsignedL:
        divZero();
        return E(M::Op::URem, t, {a, b});
    case ToUnsignedLong:
        return E(M::Op::ZExt32, Ty::I64, {a});
    case FloatToRawBits:
        return E(M::Op::FToBits, Ty::I32, {a});
    case DoubleToRawBits:
        return E(M::Op::FToBits, Ty::I64, {a});
    case BitsToFloat:
        return E(M::Op::BitsToF, Ty::F32, {E(M::Op::ZExt32, Ty::I64, {a})});
    case BitsToDouble:
        return E(M::Op::BitsToF, Ty::F64, {a});
    case FloatToBits:
    case DoubleToBits:
        return canonBits(t, a);
    case IsNaNF:
    case IsNaND:
        return FCmp(M::Cond::Unordered, a, a);
    case IsFiniteF:
    case IsFiniteD:
    case IsInfiniteF:
    case IsInfiniteD: {
        bool dbl = t == Ty::F64;
        MV inf = K(dbl ? 0x7ff0000000000000ll : 0x7f800000, t);
        bool finite = id == IsFiniteF || id == IsFiniteD;
        return FCmp(finite ? M::Cond::Lt : M::Cond::Eq, FAbsBits(t, a), inf);
    }
    case CompareF:
    case CompareD: {
        MV lt = FCmp(M::Cond::Lt, a, b), gt = FCmp(M::Cond::Gt, a, b);
        MV fast = E(M::Op::Sub, Ty::I32, {gt, lt});
        MV slow = signOf(canonBits(t, a), canonBits(t, b));
        return sel(Ty::I32, E(M::Op::Or, Ty::I32, {lt, gt}), fast, slow);
    }
    default:
        m_error = std::string("intrinsic ") + Opt::IntrinsicName(id);
        return M::None;
    }
}

bool Lowering::LowerTerminator(H::BlockId hb, H::ValueId v) {
    const H::Value& x = G.V(v);
    const H::Block& blk = G.B(hb);
    switch (x.op) {
    case H::Op::Jump:
    case H::Op::TryJump:
        F.Jump(m_cur, m_head[blk.succs[0].target], EdgeArgs(hb, 0));
        return true;
    case H::Op::Branch:
        F.Branch(m_cur, Get(G.Operand(v, 0)), m_head[blk.succs[0].target], m_head[blk.succs[1].target],
                 EdgeArgs(hb, 0), EdgeArgs(hb, 1));
        return true;
    case H::Op::Switch: {
        auto* table = x.Ptr<H::SwitchTable>();
        E(M::Op::Switch, Ty::Void, {Get(G.Operand(v, 0))});
        for (u32 i = 0; i < blk.succs.size(); ++i)
            F.AddSucc(m_cur, m_head[blk.succs[i].target], EdgeArgs(hb, i));
        F.B(m_cur).switchKeys.assign(table->keys, table->keys + table->count);
        return true;
    }
    case H::Op::Return: {
        MV r = x.operandCount ? To64(G.V(G.Operand(v, 0)).type, Get(G.Operand(v, 0))) : M::None;
        if (!m_leaf)
            PopFrame();
        F.Ret(m_cur, r == M::None ? K(0) : r);
        return true;
    }
    case H::Op::Throw: {
        MV e = Get(G.Operand(v, 0));
        MB exit = blk.succs.empty() ? Unwind() : Dispatch(hb, 0);
        MB store = NewBlock();
        MB npe = NewBlock(true);
        Branch(Cmp(M::Cond::Eq, e, K(0)), npe, store);
        m_cur = npe;
        SetSite(x.bci);
        Call(Fn(&HThrow), Ty::I64, {m_thread, K(i64(ThrowKind::Null)), K(0), K(0)});
        F.Jump(m_cur, exit);
        m_cur = store;
        if (m_leaf)
            SetSite(x.bci);
        St(M::Mem::U64, m_thread, OffException, e);
        F.Jump(m_cur, exit);
        return true;
    }
    case H::Op::Unreachable:
        SetSite(x.bci);
        Call(Fn(&HThrow), Ty::I64, {m_thread, K(i64(ThrowKind::Internal)), K(0), K(0)});
        F.Jump(m_cur, Unwind());
        return true;
    default:
        m_error = std::format("unsupported terminator {}", H::OpName(x.op));
        return false;
    }
}

bool Lowering::Run(std::string& error) {
    std::vector<H::BlockId> rpo = G.ReversePostOrder();
    std::vector<u32> rpoIndex(G.BlockCount(), NoIndex);
    for (u32 i = 0; i < rpo.size(); ++i)
        rpoIndex[rpo[i]] = i;
    m_map.assign(G.ValueCount(), M::None);
    m_head.assign(G.BlockCount(), M::None);

    u32 maxArgs = 1;
    for (H::BlockId b : rpo)
        G.ForEachValue(b, [&](H::ValueId v) {
            H::Op op = G.V(v).op;
            if (H::IsInvoke(op) || op == H::Op::NewMultiArray)
                maxArgs = std::max(maxArgs, G.OperandCount(v));
        });

    MB entry = NewBlock();
    m_cur = entry;
    m_thread = E(M::Op::Thread, Ty::I64);
    bool loops = false;
    for (H::BlockId b : rpo)
        for (const H::Edge& e : G.B(b).succs)
            loops |= rpoIndex[e.target] != NoIndex && rpoIndex[e.target] <= rpoIndex[b];
    if (loops)
        m_pollAddr = KS(m_vm.SafepointWord(), "vm:safepoint");
    bool allocates = false;
    for (H::BlockId b : rpo)
        for (H::ValueId v = G.B(b).first; v != NoIndex && !allocates; v = G.V(v).next)
            allocates = G.V(v).op == H::Op::New || G.V(v).op == H::Op::NewArray || G.V(v).op == H::Op::Box;
    if (allocates)
        m_bump = E(M::Op::Add, Ty::I64, {m_thread, K(OffTlab)});
    const auto& entryParams = G.B(G.Entry()).params;
    std::vector<MV> incoming;
    for (u32 i = 0; i < std::min<u32>(u32(entryParams.size()), RegisterArgs); ++i)
        incoming.push_back(E(M::Op::Args, Ty::I64, {}, i));
    MV rest = entryParams.size() > RegisterArgs ? E(M::Op::Args, Ty::I64, {}, RegisterArgs) : M::None;
    m_frame = E(M::Op::StackAddr, Ty::I64, {}, sizeof(Frame));
    m_argArea = E(M::Op::StackAddr, Ty::I64, {}, 8 * i64(maxArgs));
    for (H::BlockId b : rpo) {
        m_head[b] = NewBlock();
        for (H::ValueId p : G.B(b).params)
            m_map[p] = F.AddParam(m_head[b], MirTy(G.V(p).type));
    }

    Insn first{};
    first.bci = 0;
    m_frameCode.insns.push_back(first);
    m_leaf = IsLeaf(rpo);
    // Prologue: depth check, then push a frame whose pc indexes the call sites recorded in m_frameCode.
    if (!m_leaf) {
    MB overflow = NewBlock(true), body = NewBlock();
    Branch(Cmp(M::Cond::Below, m_frame, Ld(M::Mem::U64, Ty::I64, m_thread, OffStackLimit)), overflow, body);
    m_cur = overflow;
    Call(Fn(&HThrow), Ty::I64, {m_thread, K(i64(ThrowKind::StackOverflow)), K(0), K(0)});
    F.Ret(m_cur, K(0));
    m_cur = body;
    PushFrame();
    if (m_counter) {
        MV addr = K(Ptr(m_counter));
        MV n = E(M::Op::Add, Ty::I32, {Ld(M::Mem::U32, Ty::I32, addr, 0), K(1, Ty::I32)});
        St(M::Mem::U32, addr, 0, n);
        MB up = NewBlock(true), go = NewBlock();
        Branch(Cmp(M::Cond::AboveEq, n, K(i64(m_tierUp), Ty::I32)), up, go);
        m_cur = up;
        SetSite(0);
        Call(Fn(&HTierUp), Ty::I64, {m_thread, K(Ptr(G.Method()))});
        F.Jump(m_cur, go);
        m_cur = go;
    }
    }
    std::vector<MV> params;
    const auto& hparams = G.B(G.Entry()).params;
    for (u32 i = 0; i < hparams.size(); ++i) {
        H::Type t = G.V(hparams[i]).type;
        if (i < RegisterArgs)
            params.push_back(From64(t, incoming[i]));
        else
            params.push_back(
                Ld(LoadMem(t == H::Type::Bool ? H::Type::I32 : t), MirTy(t), rest, 8 * i64(i - RegisterArgs)));
    }
    F.Jump(m_cur, m_head[G.Entry()], params);

    for (H::BlockId hb : rpo) {
        m_hb = hb;
        m_cur = m_head[hb];
        // Poll the lock at the top of every block with a back edge, before any compare its branch may fuse with.
        bool latch = false;
        for (const H::Edge& e : G.B(hb).succs)
            if (rpoIndex[e.target] != NoIndex && rpoIndex[e.target] <= rpoIndex[hb])
                latch = true;
        if (latch)
            Poll();
        H::ValueId term = G.Terminator(hb);
        if (term == NoIndex) {
            error = "block without terminator";
            return false;
        }
        for (H::ValueId v = G.B(hb).first; v != NoIndex; v = G.V(v).next) {
            m_value = v;
            bool ok = v == term ? LowerTerminator(hb, v) : LowerValue(v);
            if (!ok) {
                error = m_error.empty() ? "lowering failed" : m_error;
                return false;
            }
        }
        if (!m_aotError.empty()) {
            error = m_aotError;
            return false;
        }
    }
    return true;
}

std::deque<InlineCache>& Caches() {
    static std::deque<InlineCache> caches;
    return caches;
}

u64 CpuMask(const R6::CpuFeatures& f) {
    bool bits[] = {f.popcnt, f.lzcnt, f.bmi1, f.bmi2, f.sse41, f.sse42, f.avx, f.avx2, f.fma, f.pclmul};
    u64 m = 0;
    for (usize i = 0; i < std::size(bits); ++i)
        m |= u64(bits[i]) << i;
    return m;
}

std::string MethodName(Vm& vm, JMethod* m) {
    if (m->clone)
        return std::format("{}.{}{}#{}", vm.Sym().Str(m->owner->name), vm.Sym().Str(m->name), vm.Sym().Str(m->desc),
                           m->clone);
    return std::format("{}.{}{}", vm.Sym().Str(m->owner->name), vm.Sym().Str(m->name), vm.Sym().Str(m->desc));
}

} // namespace

Jit::Jit(Vm& vm) : m_vm(vm) {
    // Reserved and committed lazily by the system: untouched pages cost nothing.
    m_table = static_cast<JitEntry*>(
        VirtualAlloc(nullptr, TableSize * sizeof(JitEntry), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    m_calls = static_cast<JitEntry*>(
        VirtualAlloc(nullptr, TableSize * sizeof(JitEntry), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (const char* e = std::getenv("RIFT_JIT"))
        m_options.enabled = std::string_view(e) != "0";
    if (const char* e = std::getenv("RIFT_RECORD"))
        m_record = std::fopen(e, "a");
    m_counters = static_cast<u32*>(VirtualAlloc(nullptr, TableSize * sizeof(u32), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (const char* e = std::getenv("RIFT_TIERED"))
        m_options.tiered = std::string_view(e) != "0";
    if (const char* e = std::getenv("RIFT_TIER_UP"))
        m_options.tierUp = u32(std::strtoul(e, nullptr, 10));
    if (const char* e = std::getenv("RIFT_OSR_THRESHOLD"))
        m_options.osr = u32(std::strtoul(e, nullptr, 10));
    if (const char* e = std::getenv("RIFT_JIT_THRESHOLD"))
        m_options.threshold = u32(std::strtoul(e, nullptr, 10));
    if (const char* e = std::getenv("RIFT_JIT_LIMIT"))
        m_options.limit = u32(std::strtoul(e, nullptr, 10));
    if (const char* e = std::getenv("RIFT_JIT_ONLY"))
        m_options.only = e;
    if (const char* e = std::getenv("RIFT_JIT_DUMP"))
        m_options.dump = e;
    m_options.trace = std::getenv("RIFT_JIT_TRACE") != nullptr;
    if (const char* e = std::getenv("RIFT_EA"))
        m_options.escapeAnalysis = std::string_view(e) != "0";
    if (const char* e = std::getenv("RIFT_UNROLL"))
        m_options.unroll = std::string_view(e) != "0";
    if (const char* e = std::getenv("RIFT_VECTORIZE"))
        m_options.vectorize = std::string_view(e) != "0";
    if (const char* e = std::getenv("RIFT_INLINE"))
        m_options.inlining = std::string_view(e) != "0";
}

std::vector<std::pair<JClass*, JMethod*>> Jit::Receivers(JClass* bound, JMethod* resolved, u32 limit) {
    usize loaded = m_vm.ClassCount();
    auto key = std::make_pair(bound, resolved);
    if (auto it = m_receivers.find(key); it != m_receivers.end() && it->second.loaded == loaded)
        return it->second.list;
    RClass* rb = m_vm.Class(bound);
    std::vector<std::pair<JClass*, JMethod*>> list;
    bool over = false;
    m_vm.ForEachClass([&](RClass& c) {
        if (over || c.isArray || c.isPrimitive || !c.jc || c.jc->IsInterface() || c.jc->IsAbstract())
            return;
        if (!m_vm.IsAssignable(&c, rb))
            return;
        if (list.size() == limit) {
            over = true;
            return;
        }
        list.push_back({c.jc, m_vm.Dispatch(&c, resolved)});
    });
    if (over)
        list.clear();
    m_receivers[key] = {loaded, list};
    return list;
}

void Jit::SetEntry(JMethod* m, JitEntry e) {
    if (m->id >= TableSize)
        return;
    m_table[m->id] = e;
    if (e)
        m_calls[m->id] = e;
}

JitEntry* Jit::CallSlot(JMethod* m) {
    JitEntry& slot = m_calls[m->id];
    if (slot)
        return &slot;
    if (JitEntry e = m_table[m->id])
        return &(slot = e);
    if (!m_stubCommon) {
        // On entry: thread, a0, a1, a2 in rcx, rdx, r8, r9, the rest pointer as the fifth argument, the method in
        // r10 and the argument count in r11. HStubInvoke takes those as its fifth to seventh arguments.
        R6::Assembler a;
        a.Load64(R6::Gpr::Rax, R6::At(R6::Gpr::Rsp, 0x28));
        a.AluRI(R6::Alu::Sub, true, R6::Gpr::Rsp, 0x48);
        a.Store(8, R6::At(R6::Gpr::Rsp, 0x20), R6::Gpr::Rax);
        a.Store(8, R6::At(R6::Gpr::Rsp, 0x28), R6::Gpr::R10);
        a.Store(8, R6::At(R6::Gpr::Rsp, 0x30), R6::Gpr::R11);
        a.Call(reinterpret_cast<const void*>(&HStubInvoke));
        a.AluRI(R6::Alu::Add, true, R6::Gpr::Rsp, 0x48);
        a.Ret();
        a.Finish();
        m_stubCommon = m_heap.Install(a.Code());
    }
    constexpr usize StubSize = 32;
    if (usize(m_stubEnd - m_stubAt) < StubSize) {
        std::vector<u8> space(64 * 1024, 0xcc);
        m_stubAt = static_cast<u8*>(m_heap.Install(space));
        m_stubEnd = m_stubAt + space.size();
    }
    u32 argc = m->IsStatic() ? 0 : 1;
    MethodDescIterator it(m_vm.Sym().Str(m->desc));
    for (TypeDesc t; it.Next(t);)
        ++argc;
    NativeFn leaf = m_vm.Native().Find(m);
    if (leaf && !m_vm.Native().IsLeaf(leaf))
        leaf = nullptr;
    R6::Assembler a;
    a.MovRI64(R6::Gpr::R10, leaf ? i64(leaf) : i64(m));
    a.MovRI(R6::Gpr::R11, leaf ? u32(argc | LeafStub) : argc);
    a.MovRI64(R6::Gpr::Rax, i64(m_stubCommon));
    a.JmpR(R6::Gpr::Rax);
    a.Finish();
    std::memcpy(m_stubAt, a.Code().data(), a.Code().size());
    slot = reinterpret_cast<JitEntry>(m_stubAt);
    m_stubAt += StubSize;
    return &slot;
}

Jit::~Jit() {
    VirtualFree(m_table, 0, MEM_RELEASE);
    VirtualFree(m_calls, 0, MEM_RELEASE);
    if (m_options.trace)
        std::fprintf(stderr, "[jit] %u methods, %zu bytes of code\n", m_compiled, m_codeBytes);
}

std::unique_ptr<H::Graph> Jit::Optimized(JMethod* m, std::string& err, bool aot, bool quick,
                                         const H::BuildOptions* build) {
    auto g = H::BuildGraph(m_vm.U(), m, build ? *build : H::BuildOptions{}, err);
    if (!g)
        return nullptr;
    Opt::PipelineStats st;
    static const bool verify = std::getenv("RIFT_VERIFY_HIR") != nullptr;
    auto check = [&](const char* step) {
        std::vector<std::string> errors;
        if (verify && !H::Verify(*g, errors))
            std::fprintf(stderr, "[verify] %s.%s after %s: %s\n", std::string(m_vm.Sym().Str(m->owner->name)).c_str(),
                         std::string(m_vm.Sym().Str(m->name)).c_str(), step, errors[0].c_str());
    };
    check("building");
    Opt::Intrinsify(*g);
    check("intrinsics");
    Opt::Optimize(*g, st);
    check("optimizing");
    // A specialized copy: what its callers promised of its parameters' fields.
    if (m->clone && m_specializer && m_specializer->Apply(*g))
        Opt::Optimize(*g, st);
    Opt::InlineOptions io;
    if (m_options.inlining) {
        if (aot) {
            // No profile says which code is hot: small callees everywhere, bigger ones in loops, and code size stays
            // proportional to the caller.
            static const u32 budget[3] = {
                [] { const char* e = std::getenv("RIFT_AOT_FACTOR"); return e ? u32(std::atoi(e)) : 4u; }(),
                [] { const char* e = std::getenv("RIFT_AOT_CALLEE"); return e ? u32(std::atoi(e)) : 40u; }(),
                [] { const char* e = std::getenv("RIFT_AOT_HOT"); return e ? u32(std::atoi(e)) : 150u; }(),
            };
            io.growthFactor = budget[0];
            io.maxCalleeSize = budget[1];
            io.maxHotCalleeSize = budget[2];
            io.loopsAreHot = true;
        }
        io.allow = [&](JMethod* callee) {
            Opt::BoxMethod box;
            return !m_vm.Native().Find(callee) && !Opt::FindIntrinsic(m_vm.U(), callee) &&
                   !Opt::IsUnsafeAccess(m_vm.U(), callee) && !Opt::FindBox(m_vm.U(), callee, box);
        };
        io.dispatch = [&](JClass* receiver, JMethod* resolved) -> JMethod* {
            JMethod* target = m_vm.Dispatch(m_vm.Class(receiver), resolved);
            return target && !target->IsAbstract() ? target : nullptr;
        };
        io.receivers = [&](JClass* bound, JMethod* resolved, u32 limit) { return Receivers(bound, resolved, limit); };
        // A static final of an initialized class keeps its handle: its class picks the implementation.
        io.varHandleClass = [&](JField* f) -> JClass* {
            if (!f->IsStatic() || f->type != BasicType::Object)
                return nullptr;
            // Ahead of time the whole program says which handle class the field can hold.
            if (m_vm.U().exactField)
                if (JClass* k = m_vm.U().exactField(f))
                    return k;
            RClass* c = m_vm.Class(f->owner);
            if (!c || c->init != InitState::Initialized)
                return nullptr;
            auto* h = std::atomic_ref(*reinterpret_cast<Object**>(m_vm.StaticAddress(f))).load(std::memory_order_acquire);
            return h ? h->klass->jc : nullptr;
        };
        if (!aot) {
            static const u32 growth = [] {
                const char* e = std::getenv("RIFT_INLINE_GROWTH");
                return e ? u32(std::atoi(e)) : 3000u;
            }();
            io.maxGrowth = quick ? std::min(growth, 1000u) : growth;
            static const u32 depth = [] {
                const char* e = std::getenv("RIFT_INLINE_DEPTH");
                return e ? u32(std::atoi(e)) : 8u;
            }();
            io.rounds = quick ? std::min(depth, 3u) : depth;
            io.profile = [&](JMethod* method, u32 bci) {
                std::vector<JClass*> out;
                for (RClass* k : m_vm.Interp().Profile(method, bci).classes)
                    out.push_back(k->jc);
                return out;
            };
            if (quick)
                io.receiverProfile = [&](JMethod* method, u32 bci) -> void* {
                    return m_vm.Interp().VirtualSite(method, bci);
                };
            // An OSR compile starts before the code after its loop ever ran: no count there says it is cold.
            bool osr = build && build->osrBci != NoIndex;
            io.unknownIsHot = osr;
            io.frequency = [&, osr](JMethod* method, u32 bci) -> i64 {
                SiteProfile p = m_vm.Interp().Profile(method, bci);
                if (osr && method == m && p.count == 0)
                    return -1;
                return p.known ? i64(p.count) : -1;
            };
        }
        // Ahead of time the whole program stands in for a profile: the classes a call's receiver can have.
        if (aot && m_vm.U().siteReceivers) {
            io.unrankedWideTarget = 40;
            io.profile = [&](JMethod* method, u32 bci) {
                if (m_specializer)
                    method = m_specializer->Original(method);
                return m_vm.U().siteReceivers(method, bci);
            };
        }
        if (aot) {
            u32 size = 0;
            for (H::BlockId b : g->ReversePostOrder())
                g->ForEachValue(b, [&](H::ValueId) { ++size; });
            // Later rounds share the budget of the first.
            io.sizeLimit = size + std::min(io.maxGrowth, std::max(io.minGrowth, size * io.growthFactor));
        }
        Opt::Inline(*g, io);
        if (Opt::Intrinsify(*g).calls)
            Opt::Optimize(*g, st);
        if (Opt::SinkBoxes(*g))
            Opt::Optimize(*g, st);
    check("Intrinsify");
    }
    if (m_options.escapeAnalysis && Opt::ScalarReplace(*g).allocations)
        Opt::Optimize(*g, st);
    check("ScalarReplace");
    if (Opt::MemoryStats ms = Opt::OptimizeMemory(*g); ms.boundsChecksRemoved || ms.loadsForwarded)
        Opt::Optimize(*g, st);
    check("OptimizeMemory");
    // Ahead of time there is time to spare: folding exposes new exact types and direct calls, so inline again
    // until nothing changes.
    static const u32 lateRounds = [] { const char* e = std::getenv("RIFT_AOT_LATE"); return e ? u32(std::atoi(e)) : 3u; }();
    for (u32 round = 0; aot && m_options.inlining && round < lateRounds; ++round) {
        if (!Opt::Inline(*g, io).inlined)
            break;
        Opt::Intrinsify(*g);
        Opt::Optimize(*g, st);
        if (Opt::SinkBoxes(*g))
            Opt::Optimize(*g, st);
        if (m_options.escapeAnalysis && Opt::ScalarReplace(*g).allocations)
            Opt::Optimize(*g, st);
        if (Opt::MemoryStats ms = Opt::OptimizeMemory(*g); ms.boundsChecksRemoved || ms.loadsForwarded)
            Opt::Optimize(*g, st);
        check("late inlining");
    }
    if (Opt::IfConvert(*g).converted)
        Opt::Optimize(*g, st);
    check("IfConvert");
    u32 versioned = 0;
    // Invariant loads leave the loops first, so the versions can test what they load.
    if (!quick)
        if (Opt::LicmStats ls = Opt::OptimizeLoops(*g, true); ls.hoisted)
            Opt::Optimize(*g, st);
    // Second-tier code only: the copies cost compile time that only hot code repays.
    while (!quick && versioned < 8 && Opt::VersionLoops(*g).loops)
        ++versioned;
    if (versioned)
        Opt::Optimize(*g, st);
    check("VersionLoops");
    // Versioning makes the calls in its copies direct: those are worth inlining now.
    if (versioned && m_options.inlining) {
        io.sites = [&](u32 b) { return g->B(b).speculated; };
        io.maxGrowth = std::min(io.maxGrowth, 150u);
        io.rounds = std::min(io.rounds, 2u);
        if (Opt::Inline(*g, io).inlined)
            Opt::Optimize(*g, st);
        check("inlining versioned loops");
    }
    if (Opt::LicmStats ls = Opt::OptimizeLoops(*g); ls.hoisted || ls.promoted) {
        Opt::Optimize(*g, st);
        // Fields kept in registers leave diamonds that only compute values.
        if (ls.promoted && Opt::IfConvert(*g).converted)
            Opt::Optimize(*g, st);
    }
    check("OptimizeLoops");
    if (Opt::ModuloInductions(*g))
        Opt::Optimize(*g, st);
    check("ModuloInductions");
    if (m_options.vectorize && R6::Target().avx2 && Opt::Vectorize(*g).loops)
        Opt::Optimize(*g, st);
    check("Vectorize");
    if (m_options.unroll && Opt::UnrollLoops(*g).loops)
        Opt::Optimize(*g, st);
    check("UnrollLoops");
    if (Opt::WidenStats ws = Opt::WidenConversions(*g); ws.conversions || ws.distributed)
        Opt::Optimize(*g, st);
    check("WidenConversions");
    if (Opt::LinearizeSums(*g))
        Opt::Optimize(*g, st);
    check("LinearizeSums");
    if (Opt::Reassociate(*g).trees)
        Opt::Optimize(*g, st);
    check("Reassociate");
    if (Opt::ReduceConstantDivision(*g))
        Opt::Optimize(*g, st);
    check("ReduceConstantDivision");
    if (Opt::MemoryStats ms = Opt::OptimizeMemory(*g); ms.boundsChecksRemoved || ms.loadsForwarded)
        Opt::Optimize(*g, st);
    check("OptimizeMemory");
    if (aot && m_specializer)
        m_specializer->Run(*g);
    check("the pipeline");
    return g;
}

JitEntry Jit::Compile(VmThread& t, JMethod* m) { return CompileTier(t, m, m_options.tiered); }

void Jit::EnableSpecialization(u32 maxCopies, std::function<bool(JMethod*)> root) {
    Opt::SpecializeOptions o;
    o.maxCopies = maxCopies;
    o.root = std::move(root);
    o.allow = [this](JMethod* callee) {
        Opt::BoxMethod box;
        Opt::Kernel kernel;
        return !Generated(m_vm.Sym().Str(callee->owner->name)) && !m_vm.Native().Find(callee) &&
               !Opt::FindIntrinsic(m_vm.U(), callee) && !Opt::IsUnsafeAccess(m_vm.U(), callee) &&
               !Opt::FindBox(m_vm.U(), callee, box) && !Opt::FindKernel(m_vm.U(), callee, kernel);
    };
    m_specializer = std::make_unique<Opt::Specializer>(m_vm.U(), std::move(o));
}

void Jit::TierUp(VmThread& t, JMethod* m) {
    m_counters[m->id] = 0;
    if (m->id < m_tier.size() && m_tier[m->id] == 2)
        return;
    if (m_tier.size() <= m->id)
        m_tier.resize(usize(m->id) + 4096, 0);
    m_tier[m->id] = 2; // also when the compile fails: the first tier stays
    Object* pending = t.exception;
    t.exception = nullptr;
    if (JitEntry e = CompileTier(t, m, false))
        SetEntry(m, e);
    t.exception = pending;
}

JitEntry Jit::CompileOsr(VmThread& t, JMethod* m, u32 bci, std::span<const u16> locals,
                         std::span<const H::Type> types) {
    H::BuildOptions o;
    o.osrBci = bci;
    o.osrLocals.assign(locals.begin(), locals.end());
    o.osrTypes.assign(types.begin(), types.end());
    return CompileTier(t, m, false, &o);
}

JitEntry Jit::CompileTier(VmThread& t, JMethod* m, bool quick, const H::BuildOptions* osr) {
#ifdef RIFT_RUNTIME_ONLY
    // Built executables run only what was compiled ahead of time.
    (void)t, (void)m, (void)quick, (void)osr;
    return nullptr;
#endif
    if (m_compiled >= m_options.limit)
        return nullptr;
    std::string name = MethodName(m_vm, m);
    if (osr)
        name += std::format("@{}", osr->osrBci);
    if (!m_options.only.empty() && name.find(m_options.only) == std::string::npos)
        return nullptr;
    std::string err;
    auto g = Optimized(m, err, false, quick, osr);
    if (!g)
        return nullptr;
    if (!osr) {
        if (m_tier.size() <= m->id)
            m_tier.resize(usize(m->id) + 4096, 0);
        if (!quick)
            m_tier[m->id] = 2;
        else if (m_tier[m->id] == 0)
            m_tier[m->id] = 1;
        m_counters[m->id] = 0;
    }

    auto& caches = Caches();
    if (const char* d = std::getenv("RIFT_HIR_DUMP"); d && name.find(d) != std::string::npos)
        std::fprintf(stderr, "%s", H::Print(*g).c_str());
    auto* frameCode = new MethodCode();
    frameCode->method = m;
    M::Function f;
    f.name = name;
    Lowering lower(m_vm, t, *g, f, *frameCode, caches, m_table, false, quick ? &m_counters[m->id] : nullptr,
                   m_options.tierUp);
    bool lowered = lower.Run(err);
    frameCode->Publish();
    if (!lowered) {
        if (m_options.trace)
            std::fprintf(stderr, "[jit] skip %s: %s\n", name.c_str(), err.c_str());
        delete frameCode;
        t.exception = nullptr;
        return nullptr;
    }
    std::vector<u8> code;
    R6::CodeStats stats;
    f.SinkCompares();
    if (!R6::Generate(f, code, err, &stats)) {
        if (m_options.trace)
            std::fprintf(stderr, "[jit] codegen failed %s: %s\n", name.c_str(), err.c_str());
        delete frameCode;
        return nullptr;
    }
    if (!m_options.dump.empty() && name.find(m_options.dump) != std::string::npos)
        std::fprintf(stderr, "%s", f.Print().c_str());
    if (const char* bytes = std::getenv("RIFT_JIT_BYTES"); bytes && name.find(bytes) != std::string::npos)
        if (std::FILE* out = std::fopen(std::format("jit-{}.bin", m_compiled).c_str(), "wb")) {
            std::fwrite(code.data(), 1, code.size(), out);
            std::fclose(out);
            std::fprintf(stderr, "[jit] wrote jit-%u.bin for %s\n", m_compiled, name.c_str());
        }
    void* entry = m_heap.Install(code);
    if (!entry)
        return nullptr;
    frameCode->SetCalls(static_cast<const u8*>(entry), code.size(), stats.callSites);
    if (Sampling())
        SamplerNameCode(entry, code.size(), name);
    ++m_compiled;
    m_codeBytes += code.size();
    if (m_options.trace)
        std::fprintf(stderr, "[jit] #%u %s: %zu bytes, %u spills\n", m_compiled, name.c_str(), code.size(),
                     stats.spills);
    return reinterpret_cast<JitEntry>(entry);
}

bool Jit::CompileForImage(VmThread& t, JMethod* m, ImageMethod& out, std::string& err) {
    if (Generated(m_vm.Sym().Str(m->owner->name))) {
        err = "generated class";
        return false;
    }
    m_vm.compilingImage = true;
    H::BuildOptions copy;
    if (m->clone)
        copy.paramExact = m_specializer->ParamsOf(m);
    auto g = Optimized(m, err, true, false, m->clone ? &copy : nullptr);
    m_vm.compilingImage = false;
    if (!g)
        return false;
    std::deque<InlineCache> caches;
    MethodCode frameCode;
    frameCode.method = m;
    M::Function f;
    f.name = MethodName(m_vm, m);
    if (const char* d = std::getenv("RIFT_HIR_DUMP"); d && f.name.find(d) != std::string::npos)
        std::fprintf(stderr, "%s", H::Print(*g).c_str());
    Lowering lower(m_vm, t, *g, f, frameCode, caches, m_table, true);
    if (!lower.Run(err)) {
        t.exception = nullptr;
        return false;
    }
    R6::CodeStats stats;
    f.SinkCompares();
    if (!R6::Generate(f, out.code, err, &stats))
        return false;
    // RIFT_CODE_SIZES=<file>: machine code and bytecode size of every method the image compiles.
    static std::FILE* sizes = [] {
        const char* p = std::getenv("RIFT_CODE_SIZES");
        return p ? std::fopen(p, "w") : nullptr;
    }();
    if (sizes)
        std::fprintf(sizes, "%zu %u %zu %s\n", out.code.size(), stats.coldStart,
                     m->info && m->info->code ? usize(m->info->code->bytecode.size()) : usize(0), f.name.c_str());
    if (const char* bytes = std::getenv("RIFT_JIT_BYTES"); bytes && f.name.find(bytes) != std::string::npos)
        if (std::FILE* o = std::fopen("aot.bin", "wb")) {
            std::fwrite(out.code.data(), 1, out.code.size(), o);
            std::fclose(o);
        }
    out.key = f.name;
    out.symbols = std::move(f.symbols);
    out.relocs = std::move(stats.relocs);
    out.literalBase = stats.literalBase;
    out.literalUses = std::move(stats.literalUses);
    out.callSites = std::move(stats.callSites);
    for (const Insn& in : frameCode.insns)
        out.siteBcis.push_back(in.bci);
    for (const FrameInfo::InlinedFrame& fr : frameCode.inlinedStore)
        out.inlined.push_back({std::string(m_vm.Sym().Str(fr.method->owner->name)) + "." +
                                   std::string(m_vm.Sym().Str(fr.method->name)) +
                                   std::string(m_vm.Sym().Str(fr.method->desc)),
                               fr.bci, fr.parent});
    for (usize i = 0; i < frameCode.inlinedSiteStore.size(); ++i)
        out.inlinedSites.push_back({frameCode.inlinedSiteStore[i], frameCode.inlinedFrameStore[i]});
    out.checks = lower.Checks();
    out.checks.push_back({"cpu", CpuMask(R6::Target())});
    return true;
}

JMethod* Jit::FindMethod(std::string_view key) {
    // A specialized copy runs as its method.
    key = key.substr(0, key.find('#'));
    usize paren = key.find('(');
    usize dot = key.rfind('.', paren);
    if (paren == std::string_view::npos || dot == std::string_view::npos)
        return nullptr;
    RClass* c = m_vm.Class(key.substr(0, dot));
    if (!c || !c->jc)
        return nullptr;
    return c->jc->DeclaredMethod(m_vm.Sym().Intern(key.substr(dot + 1, paren - dot - 1)), m_vm.Sym().Intern(key.substr(paren)));
}

JField* Jit::FindField(std::string_view key) {
    usize colon = key.find(':');
    usize dot = key.rfind('.', colon);
    if (colon == std::string_view::npos || dot == std::string_view::npos)
        return nullptr;
    RClass* c = m_vm.Class(key.substr(0, dot));
    if (!c || !c->jc)
        return nullptr;
    return c->jc->DeclaredField(m_vm.Sym().Intern(key.substr(dot + 1, colon - dot - 1)), m_vm.Sym().Intern(key.substr(colon + 1)));
}

bool Jit::Resolve(VmThread& t, std::string_view sym, FrameInfo* frame, u64& out, std::string& err) {
    usize colon = sym.find(':');
    std::string_view kind = sym.substr(0, colon), name = sym.substr(colon + 1);
    auto fail = [&] {
        err = std::format("unresolved symbol {}", sym);
        return false;
    };
    if (kind == "fn") {
        for (const HelperInfo& h : Helpers())
            if (name == h.name)
                return out = u64(h.address), true;
        return fail();
    }
    if (Generated(sym))
        return fail();
    if (kind == "class") {
        RClass* c = m_vm.Class(name);
        return c ? (out = u64(Ptr(c)), true) : fail();
    }
    if (kind == "mirror") {
        RClass* c = m_vm.Class(name);
        Object* mirror = c ? m_vm.Mirror(t, c) : nullptr;
        return mirror ? (out = u64(Ptr(mirror)), true) : fail();
    }
    if (kind == "method" || kind == "slot" || kind == "native") {
        JMethod* m = FindMethod(name);
        if (!m)
            return fail();
        if (kind == "method")
            out = u64(Ptr(m));
        else if (kind == "slot")
            out = m->id < TableSize ? u64(Ptr(CallSlot(m))) : 0;
        else if (NativeFn fn = m_vm.Native().Find(m))
            out = u64(Fn(fn));
        else
            return fail();
        return out != 0 || fail();
    }
    if (kind == "copy") {
        auto [it, fresh] = m_copyCells.try_emplace(std::string(name), nullptr);
        if (fresh) {
            // Installed right away: a copy has no slot whose stub would install it on its first call. The cell is
            // known before, so copies calling each other find it.
            JitEntry* cell = &m_copyCellStore.emplace_back(nullptr);
            it->second = cell;
            JMethod* m = FindMethod(name);
            if (!m || m->id >= TableSize)
                return fail();
            std::string why;
            if (!InstallCopy(t, name, cell, why)) {
                if (m_imageTrace)
                    std::fprintf(stderr, "[image] %s\n", why.c_str());
                // The method itself does the same.
                *cell = *CallSlot(m);
            }
        }
        return out = u64(Ptr(it->second)), true;
    }
    if (kind == "static") {
        JField* f = FindField(name);
        u8* addr = f ? m_vm.StaticAddress(f) : nullptr;
        return addr ? (out = u64(Ptr(addr)), true) : fail();
    }
    if (kind == "str") {
        Object* s = m_vm.ConstantString(t, m_vm.Sym().Intern(name));
        return s ? (out = u64(Ptr(s)), true) : fail();
    }
    if (kind == "symid")
        return out = m_vm.Sym().Intern(name).id, true;
    if (kind == "vm") {
        const void* p = name == "safepoint" ? static_cast<const void*>(m_vm.SafepointWord())
                        : name == "jit.table" ? static_cast<const void*>(m_table)
                        : name == "jit.calls" ? static_cast<const void*>(m_calls)
                                                 : nullptr;
        return p ? (out = u64(Ptr(p)), true) : fail();
    }
    if (kind == "self") {
        if (name == "frame")
            return out = u64(Ptr(frame)), true;
        if (name.starts_with("cache:"))
            return out = u64(Ptr(&Caches().emplace_back())), true;
    }
    return fail();
}

void Jit::AddLinked(LinkedImage image, const u8* text, u64* table) {
    m_linked = image;
    m_linkedText = text;
    m_linkedTable = table;
    m_slotFilled.assign(m_linked.slotNames.size(), 0);
    SortImageIndex(u32(m_linked.methods.size()));
    m_imageTrace = std::getenv("RIFT_IMAGE_TRACE") != nullptr;
}

bool Jit::InstallCopy(VmThread& t, std::string_view key, JitEntry* cell, std::string& err) {
    i64 index = FindImageMethod(key);
    if (index < 0) {
        err = std::format("copy not found: {}", key);
        return false;
    }
    Object* pending = t.exception;
    t.exception = nullptr;
    bool ok;
    if (m_linkedText) {
        ok = InstallLinked(t, u32(index), err, cell);
    } else {
        ImageMethod im;
        ok = m_image.LoadMethod(u32(index), im) ? Install(t, im, err, cell) : (err = "corrupt image method", false);
    }
    t.exception = pending;
    return ok;
}

bool Jit::InstallLinked(VmThread& t, u32 index, std::string& err, JitEntry* cell) {
    const LinkedMethod& lm = m_linked.methods[index];
    std::string_view key = m_linked.Str(lm.key);
    JMethod* m = FindMethod(key);
    if (!m || m->id >= TableSize) {
        err = std::format("method not found: {}", key);
        return false;
    }
    for (u32 i = 0; i < lm.checkCount; ++i) {
        const LinkedCheck& c = m_linked.checks[m_linked.checkRefs[lm.checks + i]];
        if (!CheckFact(m_linked.Str(c.name), c.value, key, err))
            return false;
    }
    // The frame names the image's own site table.
    auto* frame = m_linkedFrames.New<FrameInfo>();
    frame->method = m;
    frame->siteCount = lm.siteCount;
    frame->siteBcis = m_linked.sites.data() + lm.sites;
    frame->code = m_linkedText + lm.code;
    frame->codeSize = lm.size;
    frame->callCount = lm.callCount;
    frame->callReturns = m_linked.callReturns.data() + lm.calls;
    frame->callSites = m_linked.callSites.data() + lm.calls;
    if (lm.inlinedSiteCount) {
        auto* inlined = m_linkedFrames.NewArray<FrameInfo::InlinedFrame>(lm.inlinedCount);
        for (u32 i = 0; i < lm.inlinedCount; ++i) {
            const LinkedInlined& fr = m_linked.inlined[lm.inlined + i];
            inlined[i] = {FindMethod(m_linked.Str(fr.method)), fr.bci, fr.parent};
        }
        auto* sites = m_linkedFrames.NewArray<u32>(lm.inlinedSiteCount);
        auto* frames = m_linkedFrames.NewArray<u32>(lm.inlinedSiteCount);
        u32 n = 0;
        for (u32 i = 0; i < lm.inlinedSiteCount; ++i) {
            u32 id = m_linked.inlinedFrames[lm.inlinedSites + i];
            if (id && id <= lm.inlinedCount && inlined[id - 1].method) {
                sites[n] = m_linked.inlinedSites[lm.inlinedSites + i];
                frames[n++] = id;
            }
        }
        frame->inlined = inlined;
        frame->inlinedSiteCount = n;
        frame->inlinedSites = sites;
        frame->inlinedFrameOf = frames;
    }
    for (u32 i = 0; i < lm.slotCount; ++i) {
        u32 slot = m_linked.slotRefs[lm.slots + i];
        if (m_slotFilled[slot])
            continue;
        std::string_view name = m_linked.Str(m_linked.slotNames[slot]);
        u64 value = 0;
        if (!Resolve(t, name, frame, value, err)) {
            t.exception = nullptr;
            return false;
        }
        m_linkedTable[slot] = value;
        m_slotFilled[slot] = !name.starts_with("self:");
    }
    if (cell)
        *cell = reinterpret_cast<JitEntry>(const_cast<u8*>(m_linkedText + lm.code));
    else
        SetEntry(m, reinterpret_cast<JitEntry>(const_cast<u8*>(m_linkedText + lm.code)));
    if (Sampling())
        SamplerNameCode(m_linkedText + lm.code, lm.size, std::string(key));
    ++m_compiled;
    return true;
}

void Jit::AddImage(Image image, std::vector<u8> bytes) {
    m_image = std::move(image);
    m_imageBytes = std::move(bytes);
    SortImageIndex(m_image.Indexed());
    m_imageTrace = std::getenv("RIFT_IMAGE_TRACE") != nullptr;
}

std::string_view Jit::ImageKey(u32 i) {
    return m_linkedText ? m_linked.Str(m_linked.methods[i].key) : m_image.IndexedKey(i);
}

void Jit::SortImageIndex(u32 count) {
    m_imageIndex.resize(count);
    for (u32 i = 0; i < count; ++i)
        m_imageIndex[i] = i;
    // A linked image keeps its methods in key order already.
    if (!m_linkedText)
        std::sort(m_imageIndex.begin(), m_imageIndex.end(), [&](u32 a, u32 b) { return ImageKey(a) < ImageKey(b); });
    m_imageIndex.shrink_to_fit();
}

i64 Jit::FindImageMethod(std::string_view key) {
    auto it = std::lower_bound(m_imageIndex.begin(), m_imageIndex.end(), key,
                               [&](u32 i, std::string_view k) { return ImageKey(i) < k; });
    return it != m_imageIndex.end() && ImageKey(*it) == key ? i64(*it) : -1;
}

JitEntry Jit::FromImage(VmThread& t, JMethod* m) {
    if ((m_imageIndex.empty() && !m_record) || m->id >= TableSize)
        return nullptr;
    if (m_imageTried.size() <= m->id)
        m_imageTried.resize(usize(m->id) + 4096, 0);
    if (m_imageTried[m->id])
        return nullptr;
    m_imageTried[m->id] = 1;
    std::string name = MethodName(m_vm, m);
    i64 index = FindImageMethod(name);
    if (index < 0) {
        if (m_record) {
            std::fprintf(m_record, "%s\n", name.c_str());
            std::fflush(m_record);
        }
        return nullptr;
    }
    std::string err;
    Object* pending = t.exception;
    t.exception = nullptr;
    bool ok;
    if (m_linkedText) {
        ok = InstallLinked(t, u32(index), err);
    } else {
        ImageMethod im;
        ok = m_image.LoadMethod(u32(index), im) ? Install(t, im, err) : (err = "corrupt image method", false);
    }
    if (!ok && m_imageTrace)
        std::fprintf(stderr, "[image] %s\n", err.c_str());
    t.exception = pending;
    return m_table[m->id];
}

bool Jit::CheckFact(std::string_view k, u64 value, std::string_view method, std::string& err) {
    u64 actual = 0;
    if (k == "cpu") {
        static const u64 host = CpuMask(R6::HostCpu());
        if ((value & ~host) != 0) {
            err = "image needs CPU features this machine lacks";
            return false;
        }
        return true;
    }
    if (k.starts_with("offset:")) {
        JField* f = FindField(k.substr(7));
        actual = f ? m_vm.FieldOffset(f) : ~0ull;
    } else if (k.starts_with("size:")) {
        RClass* c = m_vm.Class(k.substr(5));
        actual = c ? c->instanceSize : ~0ull;
    } else if (k.starts_with("depth:")) {
        RClass* c = m_vm.Class(k.substr(6));
        actual = c ? c->depth : ~0ull;
    } else if (k.starts_with("vslot:") || k.starts_with("islot:")) {
        JMethod* target = FindMethod(k.substr(6));
        if (target)
            m_vm.Class(target->owner);
        actual = !target ? ~0ull : k[0] == 'v' ? m_vm.VSlot(target) : m_vm.ISlot(target);
    }
    if (actual != value) {
        err = std::format("{}: layout changed for {}", method, k);
        return false;
    }
    return true;
}

bool Jit::Install(VmThread& t, const ImageMethod& im, std::string& err, JitEntry* cell) {
    JMethod* m = FindMethod(im.key);
    if (!m || m->id >= TableSize) {
        err = "method not found: " + im.key;
        return false;
    }
    for (auto& [key, value] : im.checks)
        if (!CheckFact(key, value, im.key, err))
            return false;
    auto* frame = new MethodCode();
    frame->method = m;
    for (u32 bci : im.siteBcis) {
        Insn in{};
        in.bci = bci;
        frame->insns.push_back(in);
    }
    for (const ImageMethod::Inlined& fr : im.inlined)
        frame->inlinedStore.push_back({FindMethod(fr.method), fr.bci, fr.parent});
    for (auto [site, id] : im.inlinedSites)
        if (id && id <= frame->inlinedStore.size() && frame->inlinedStore[id - 1].method) {
            frame->inlinedSiteStore.push_back(site);
            frame->inlinedFrameStore.push_back(id);
        }
    frame->Publish();
    std::vector<u64> values(im.symbols.size());
    for (usize i = 0; i < im.symbols.size(); ++i)
        if (!Resolve(t, im.symbols[i], frame, values[i], err)) {
            delete frame;
            t.exception = nullptr;
            return false;
        }
    std::span<const u8> src = im.Code();
    std::vector<u8> code(src.begin(), src.end());
    for (const R6::Reloc& r : im.relocs)
        std::memcpy(code.data() + r.offset, &values[r.sym], 8);
    void* entry = m_heap.Install(code);
    if (!entry) {
        delete frame;
        err = "code heap full";
        return false;
    }
    frame->SetCalls(static_cast<const u8*>(entry), code.size(), im.callSites);
    if (cell)
        *cell = reinterpret_cast<JitEntry>(entry);
    else
        SetEntry(m, reinterpret_cast<JitEntry>(entry));
    if (Sampling())
        SamplerNameCode(entry, code.size(), im.key);
    ++m_compiled;
    m_codeBytes += code.size();
    return true;
}

} // namespace Rift::Runtime
