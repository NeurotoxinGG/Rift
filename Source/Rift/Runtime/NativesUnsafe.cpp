#include "Rift/Runtime/NativeSupport.h"

#include "Rift/Runtime/MemoryReport.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#ifdef _WIN32
#include <malloc.h>
#else
#include <malloc.h>
#endif

namespace Rift::Runtime {

namespace {

inline u8* Addr(const u64* a, u32 base) { return reinterpret_cast<u8*>(a[base]) + a[base + 1]; }

// Arguments: this, base, offset[, values...]
template <typename T> u64 Get(VmThread&, const u64* a) {
    T v = *reinterpret_cast<T*>(Addr(a, 1));
    if constexpr (std::is_same_v<T, i32> || std::is_same_v<T, i16> || std::is_same_v<T, i8>)
        return u64(i64(v));
    else if constexpr (std::is_same_v<T, f32>)
        return u64(std::bit_cast<u32>(v));
    else if constexpr (std::is_same_v<T, f64>)
        return std::bit_cast<u64>(v);
    else if constexpr (std::is_same_v<T, bool>)
        return v ? 1 : 0;
    else
        return u64(v);
}

template <typename T> u64 Put(VmThread&, const u64* a) {
    T* p = reinterpret_cast<T*>(Addr(a, 1));
    if constexpr (std::is_same_v<T, f32>)
        *p = std::bit_cast<f32>(u32(a[3]));
    else if constexpr (std::is_same_v<T, f64>)
        *p = std::bit_cast<f64>(a[3]);
    else if constexpr (std::is_same_v<T, bool>)
        *p = a[3] & 1;
    else
        *p = T(a[3]);
    return 0;
}

// Raw address forms: this, address[, value]
template <typename T> u64 GetRaw(VmThread& t, const u64* a) {
    u64 b[3] = {a[0], 0, a[1]};
    return Get<T>(t, b);
}

template <typename T> u64 PutVolatile(VmThread& t, const u64* a) {
    Put<T>(t, a);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return 0;
}

template <typename T> u64 CompareAndSet(VmThread&, const u64* a) {
    T expected = T(a[3]);
    return std::atomic_ref(*reinterpret_cast<T*>(Addr(a, 1))).compare_exchange_strong(expected, T(a[4]));
}

template <typename T> u64 CompareAndExchange(VmThread&, const u64* a) {
    T old = T(a[3]);
    std::atomic_ref(*reinterpret_cast<T*>(Addr(a, 1))).compare_exchange_strong(old, T(a[4]));
    if constexpr (std::is_same_v<T, i32>)
        return u64(i64(old));
    else
        return u64(old);
}

JField* FieldOf(VmThread& t, Object* field) {
    Vm& vm = V(t);
    RClass* c = vm.FromMirror(field->At<Object*>(Off(t, "java/lang/reflect/Field", "clazz")));
    i32 slot = field->At<i32>(Off(t, "java/lang/reflect/Field", "slot"));
    return c && slot >= 0 && u32(slot) < c->jc->fields.size() ? &c->jc->fields[slot] : nullptr;
}

u64 ObjectFieldOffset0(VmThread& t, const u64* a) {
    JField* f = FieldOf(t, ArgRef(a, 1));
    return f ? RetLong(V(t).FieldOffset(f)) : Throw(t, "java/lang/IllegalArgumentException");
}

u64 ObjectFieldOffset1(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    RClass* c = vm.FromMirror(ArgRef(a, 1));
    std::string name = Utf8(t, ArgRef(a, 2));
    for (JField& f : c->jc->fields)
        if (!f.IsStatic() && vm.Sym().Str(f.name) == name)
            return RetLong(vm.FieldOffset(&f));
    return Throw(t, "java/lang/InternalError", name);
}

u64 KnownObjectFieldOffset0(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    RClass* c = vm.FromMirror(ArgRef(a, 1));
    std::string name = Utf8(t, ArgRef(a, 2));
    for (JField& f : c->jc->fields)
        if (vm.Sym().Str(f.name) == name)
            return f.IsStatic() ? RetLong(-2) : RetLong(vm.FieldOffset(&f));
    return RetLong(-1);
}

u64 StaticFieldBase0(VmThread& t, const u64* a) {
    JField* f = FieldOf(t, ArgRef(a, 1));
    if (!f)
        return Throw(t, "java/lang/IllegalArgumentException");
    return Ret(V(t).Mirror(t, V(t).Class(f->owner)));
}

u64 StaticFieldOffset0(VmThread& t, const u64* a) {
    JField* f = FieldOf(t, ArgRef(a, 1));
    if (!f)
        return Throw(t, "java/lang/IllegalArgumentException");
    Vm& vm = V(t);
    Object* mirror = vm.Mirror(t, vm.Class(f->owner));
    return RetLong(i64(vm.StaticAddress(f) - reinterpret_cast<u8*>(mirror)));
}

u64 ArrayBaseOffset0(VmThread&, const u64*) { return RetInt(ArrayHeaderSize); }
u64 ArrayIndexScale0(VmThread& t, const u64* a) {
    RClass* c = V(t).FromMirror(ArgRef(a, 1));
    return RetInt(c && c->isArray ? 1 << c->elemShift : 0);
}

u64 ShouldBeInitialized0(VmThread& t, const u64* a) {
    RClass* c = V(t).FromMirror(ArgRef(a, 1));
    return c->init != InitState::Initialized;
}

u64 EnsureClassInitialized0(VmThread& t, const u64* a) {
    V(t).Initialize(t, V(t).FromMirror(ArgRef(a, 1)));
    return 0;
}

u64 AllocateInstance(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    RClass* c = vm.FromMirror(ArgRef(a, 1));
    if (c->isArray || c->isPrimitive || c->jc->IsAbstract())
        return Throw(t, "java/lang/InstantiationException", c->Name());
    if (!vm.Initialize(t, c))
        return 0;
    return Ret(vm.New(t, c));
}

u64 ThrowException(VmThread& t, const u64* a) { return V(t).ThrowObject(t, ArgRef(a, 1)), 0; }

std::atomic<i64> g_unsafeBytes = 0;

usize BlockSize(void* p) {
#ifdef _WIN32
    return p ? _msize(p) : 0;
#else
    return p ? malloc_usable_size(p) : 0;
#endif
}

u64 AllocateMemory0(VmThread&, const u64* a) {
    void* p = std::malloc(std::max<usize>(a[1], 1));
    g_unsafeBytes += i64(BlockSize(p));
    return Ret(p);
}
u64 ReallocateMemory0(VmThread&, const u64* a) {
    auto* old = reinterpret_cast<void*>(a[1]);
    i64 before = i64(BlockSize(old));
    void* p = std::realloc(old, std::max<usize>(a[2], 1));
    if (p)
        g_unsafeBytes += i64(BlockSize(p)) - before;
    return Ret(p);
}
u64 FreeMemory0(VmThread&, const u64* a) {
    auto* p = reinterpret_cast<void*>(a[1]);
    g_unsafeBytes -= i64(BlockSize(p));
    std::free(p);
    return 0;
}

u64 SetMemory0(VmThread&, const u64* a) {
    std::memset(Addr(a, 1), int(u8(a[4])), usize(a[3]));
    return 0;
}

u64 CopyMemory0(VmThread&, const u64* a) {
    std::memmove(Addr(a, 3), Addr(a, 1), usize(a[5]));
    return 0;
}

u64 CopySwapMemory0(VmThread&, const u64* a) {
    u8* src = Addr(a, 1);
    u8* dst = Addr(a, 3);
    usize bytes = a[5], elem = a[6];
    for (usize i = 0; i < bytes; i += elem)
        for (usize j = 0; j < elem; ++j)
            dst[i + j] = src[i + elem - 1 - j];
    return 0;
}

u64 Park(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    bool absolute = a[1] & 1;
    i64 time = ArgLong(a, 2);
    if (t.parkPermit) {
        t.parkPermit = false;
        return 0;
    }
    if (t.interrupted)
        return 0;
    using namespace std::chrono;
    t.blockedOn = &t.parkCv;
    vm.SetThreadStatus(t.javaThread, absolute || time > 0 ? ThreadStatus::TimedParked : ThreadStatus::Parked);
    if (absolute) {
        auto until = system_clock::time_point(milliseconds(time));
        t.parkCv.wait_until(vm.Lock(), until);
    } else if (time > 0) {
        t.parkCv.wait_for(vm.Lock(), nanoseconds(time));
    } else if (time == 0) {
        t.parkCv.wait(vm.Lock());
    }
    t.blockedOn = nullptr;
    vm.SetThreadStatus(t.javaThread, ThreadStatus::Runnable);
    t.parkPermit = false;
    return 0;
}

u64 Unpark(VmThread& t, const u64* a) {
    Object* jt = ArgRef(a, 1);
    if (!jt)
        return 0;
    auto* vt = reinterpret_cast<VmThread*>(jt->At<i64>(Off(t, "java/lang/Thread", "eetop")));
    if (vt) {
        vt->parkPermit = true;
        vt->parkCv.notify_all();
    }
    return 0;
}

u64 Noop(VmThread&, const u64*) { return 0; }

u64 FullFence(VmThread&, const u64*) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return 0;
}

u64 GetLoadAverage0(VmThread&, const u64*) { return RetInt(-1); }

} // namespace

void RegisterUnsafeNatives(Natives& n) {
    static bool reported = (AddMemorySource("unsafe memory", [] { return usize(std::max<i64>(0, g_unsafeBytes)); }), true);
    (void)reported;
    constexpr std::string_view U = "jdk/internal/misc/Unsafe";
#define ACCESS(Name, T, D)                                                                                             \
    n.Register(U, "get" Name, "(Ljava/lang/Object;J)" D, Get<T>);                                                     \
    n.Register(U, "get" Name "Volatile", "(Ljava/lang/Object;J)" D, Get<T>);                                          \
    n.Register(U, "put" Name, "(Ljava/lang/Object;J" D ")V", Put<T>);                                                 \
    n.Register(U, "put" Name "Volatile", "(Ljava/lang/Object;J" D ")V", PutVolatile<T>);                              \
    n.Leaf(Get<T>);                                                                                                    \
    n.Leaf(Put<T>);                                                                                                    \
    n.Leaf(PutVolatile<T>);
    ACCESS("Int", i32, "I")
    ACCESS("Long", i64, "J")
    ACCESS("Short", i16, "S")
    ACCESS("Char", u16, "C")
    ACCESS("Byte", i8, "B")
    ACCESS("Boolean", bool, "Z")
    ACCESS("Float", f32, "F")
    ACCESS("Double", f64, "D")
    ACCESS("Reference", u64, "Ljava/lang/Object;")
#undef ACCESS
    n.Register(U, "getUncompressedObject", "(J)Ljava/lang/Object;", GetRaw<u64>);
    n.Register(U, "compareAndSetInt", "(Ljava/lang/Object;JII)Z", CompareAndSet<u32>);
    n.Register(U, "compareAndSetLong", "(Ljava/lang/Object;JJJ)Z", CompareAndSet<u64>);
    n.Register(U, "compareAndSetReference", "(Ljava/lang/Object;JLjava/lang/Object;Ljava/lang/Object;)Z",
               CompareAndSet<u64>);
    n.Register(U, "compareAndExchangeInt", "(Ljava/lang/Object;JII)I", CompareAndExchange<i32>);
    n.Register(U, "compareAndExchangeLong", "(Ljava/lang/Object;JJJ)J", CompareAndExchange<u64>);
    n.Register(U, "compareAndExchangeReference",
               "(Ljava/lang/Object;JLjava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", CompareAndExchange<u64>);
    n.Register(U, "registerNatives", "()V", Noop);
    n.Register(U, "objectFieldOffset0", "(Ljava/lang/reflect/Field;)J", ObjectFieldOffset0);
    n.Register(U, "objectFieldOffset1", "(Ljava/lang/Class;Ljava/lang/String;)J", ObjectFieldOffset1);
    n.Register(U, "knownObjectFieldOffset0", "(Ljava/lang/Class;Ljava/lang/String;)J", KnownObjectFieldOffset0);
    n.Register(U, "staticFieldBase0", "(Ljava/lang/reflect/Field;)Ljava/lang/Object;", StaticFieldBase0);
    n.Register(U, "staticFieldOffset0", "(Ljava/lang/reflect/Field;)J", StaticFieldOffset0);
    n.Register(U, "arrayBaseOffset0", "(Ljava/lang/Class;)I", ArrayBaseOffset0);
    n.Register(U, "arrayIndexScale0", "(Ljava/lang/Class;)I", ArrayIndexScale0);
    n.Register(U, "shouldBeInitialized0", "(Ljava/lang/Class;)Z", ShouldBeInitialized0);
    n.Register(U, "ensureClassInitialized0", "(Ljava/lang/Class;)V", EnsureClassInitialized0);
    n.Register(U, "allocateInstance", "(Ljava/lang/Class;)Ljava/lang/Object;", AllocateInstance);
    n.Register(U, "throwException", "(Ljava/lang/Throwable;)V", ThrowException);
    n.Register(U, "allocateMemory0", "(J)J", AllocateMemory0);
    n.Register(U, "reallocateMemory0", "(JJ)J", ReallocateMemory0);
    n.Register(U, "freeMemory0", "(J)V", FreeMemory0);
    n.Register(U, "setMemory0", "(Ljava/lang/Object;JJB)V", SetMemory0);
    n.Register(U, "copyMemory0", "(Ljava/lang/Object;JLjava/lang/Object;JJ)V", CopyMemory0);
    n.Register(U, "copySwapMemory0", "(Ljava/lang/Object;JLjava/lang/Object;JJJ)V", CopySwapMemory0);
    n.Register(U, "park", "(ZJ)V", Park);
    n.Register(U, "unpark", "(Ljava/lang/Object;)V", Unpark);
    n.Register(U, "fullFence", "()V", FullFence);
    n.Register(U, "loadFence", "()V", Noop);
    n.Register(U, "storeFence", "()V", Noop);
    n.Register(U, "getLoadAverage0", "([DI)I", GetLoadAverage0);
    n.Register(U, "writeback0", "(J)V", Noop);
    n.Register(U, "writebackPreSync0", "()V", Noop);
    n.Register(U, "writebackPostSync0", "()V", Noop);
    n.Register("jdk/internal/misc/ScopedMemoryAccess", "registerNatives", "()V", Noop);
    for (NativeFn fn : {NativeFn(GetRaw<u64>), NativeFn(CompareAndSet<u32>), NativeFn(CompareAndSet<u64>),
                        NativeFn(CompareAndExchange<i32>), NativeFn(CompareAndExchange<u64>), NativeFn(Noop),
                        NativeFn(FullFence), NativeFn(ArrayBaseOffset0), NativeFn(AllocateMemory0),
                        NativeFn(ReallocateMemory0), NativeFn(FreeMemory0), NativeFn(SetMemory0), NativeFn(CopyMemory0),
                        NativeFn(CopySwapMemory0)})
        n.Leaf(fn);
}

} // namespace Rift::Runtime
