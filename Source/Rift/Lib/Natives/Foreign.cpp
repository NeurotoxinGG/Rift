#include "Rift/Lib/Natives/Support.h"
#include "Rift/R6/CodeHeap.h"
#include "Rift/R6/X64.h"

#include <cerrno>

#include <winsock2.h>
#include <windows.h>

namespace Rift::Runtime {

// The foreign function and memory API on Windows x64. The class library works out where each argument of a call
// goes, as VMStorage registers and stack offsets; Rift generates a thunk per shape that moves the values there.
// A downcall runs through linkToNative, whose last argument is the NativeEntryPoint; an upcall stub is a native
// function that collects its arguments and runs a method handle.

namespace {

using namespace R6;

constexpr u8 IntegerStorage = 0, VectorStorage = 1, StackStorage = 3;
constexpr std::string_view Vms = "jdk/internal/foreign/abi/VMStorage";

struct Storage {
    u8 type = 0;
    i32 index = 0; // register number, or byte offset into the stack arguments
};

R6::CodeHeap& Thunks() {
    static R6::CodeHeap heap;
    return heap;
}

Storage StorageOf(VmThread& t, Object* s) {
    return {s->At<u8>(Off(t, Vms, "type")), s->At<i32>(Off(t, Vms, "indexOrOffset"))};
}

std::vector<Storage> StoragesOf(VmThread& t, Array* a) {
    std::vector<Storage> out;
    for (i32 i = 0; a && i < a->length; ++i)
        out.push_back(StorageOf(t, a->Elements<Object*>()[i]));
    return out;
}

BasicType TypeOf(VmThread& t, Object* mirror) {
    RClass* c = V(t).FromMirror(mirror);
    return c && c->isPrimitive ? c->jc->elementType : BasicType::Object;
}

// A method type's parameter types and return type.
std::pair<std::vector<BasicType>, BasicType> Signature(VmThread& t, Object* methodType) {
    constexpr std::string_view Mt = "java/lang/invoke/MethodType";
    auto* params = methodType->At<Array*>(Off(t, Mt, "ptypes"));
    std::vector<BasicType> types;
    for (i32 i = 0; i < params->length; ++i)
        types.push_back(TypeOf(t, params->Elements<Object*>()[i]));
    return {types, TypeOf(t, methodType->At<Object*>(Off(t, Mt, "rtype")))};
}

// A Java value of type b from a native register's 64 bits.
u64 Normalize(BasicType b, u64 v) {
    switch (b) {
    case BasicType::Boolean:
        return (v & 0xff) != 0;
    case BasicType::Byte:
        return RetInt(i8(v));
    case BasicType::Char:
        return u16(v);
    case BasicType::Short:
        return RetInt(i16(v));
    case BasicType::Int:
        return RetInt(i32(v));
    case BasicType::Float:
        return u32(v);
    case BasicType::Void:
        return 0;
    default:
        return v;
    }
}

u32 StackBytes(const std::vector<Storage>& args) {
    u32 bytes = 0;
    for (const Storage& s : args)
        if (s.type == StackStorage)
            bytes = std::max<u32>(bytes, u32(s.index) + 8);
    return bytes;
}

// Downcalls

struct Downcall {
    using Thunk = void (*)(const u64* args, u64* out);
    Thunk thunk = nullptr;
    std::vector<BasicType> params;
    BasicType ret = BasicType::Void;
    i32 capturedStateMask = 0;
    bool needsTransition = true;
    bool needsReturnBuffer = false;
    i32 capturedStateArg = -1;
};

// void thunk(const u64* args, u64* out): out[0] gets rax and out[1] xmm0.
// targetArg is the argument holding the function, which the class library passes in a placeholder.
Downcall::Thunk MakeDowncallThunk(const std::vector<Storage>& args, usize targetArg) {
    Assembler a;
    a.Push(Gpr::Rbp);
    a.MovRR(true, Gpr::Rbp, Gpr::Rsp);
    a.Push(Gpr::Rbx);
    a.Push(Gpr::Rsi);
    a.MovRR(true, Gpr::Rbx, Gpr::Rcx);
    a.MovRR(true, Gpr::Rsi, Gpr::Rdx);
    u32 frame = (32 + StackBytes(args) + 15) & ~15u;
    a.AluRI(Alu::Sub, true, Gpr::Rsp, i32(frame));
    for (usize i = 0; i < args.size(); ++i)
        if (args[i].type == StackStorage) {
            a.Load64(Gpr::Rax, At(Gpr::Rbx, i32(i * 8)));
            a.Store(8, At(Gpr::Rsp, 32 + args[i].index), Gpr::Rax);
        }
    for (usize i = 0; i < args.size(); ++i) {
        if (args[i].type == IntegerStorage)
            a.Load64(Gpr(args[i].index), At(Gpr::Rbx, i32(i * 8)));
        else if (args[i].type == VectorStorage)
            a.LoadX(true, Xmm(args[i].index), At(Gpr::Rbx, i32(i * 8)));
    }
    a.Load64(Gpr::R10, At(Gpr::Rbx, i32(targetArg * 8)));
    a.CallR(Gpr::R10);
    a.Store(8, At(Gpr::Rsi, 0), Gpr::Rax);
    a.StoreX(true, At(Gpr::Rsi, 8), Xmm::X0);
    a.Lea(Gpr::Rsp, At(Gpr::Rbp, -16));
    a.Pop(Gpr::Rsi);
    a.Pop(Gpr::Rbx);
    a.Pop(Gpr::Rbp);
    a.Ret();
    a.Finish();
    return reinterpret_cast<Downcall::Thunk>(Thunks().Install(a.Code()));
}

// NativeEntryPoint.makeDowncallStub(type, abi, argStorage, retStorage, needsReturnBuffer, capturedStateMask,
// needsTransition).
u64 MakeDowncallStub(VmThread& t, const u64* a) {
    Object* type = ArgRef(a, 0);
    Object* abi = ArgRef(a, 1);
    std::vector<Storage> args = StoragesOf(t, static_cast<Array*>(ArgRef(a, 2)));
    Object* targetStorage = abi->At<Object*>(Off(t, "jdk/internal/foreign/abi/ABIDescriptor", "targetAddrStorage"));
    Storage target = StorageOf(t, targetStorage);
    usize targetArg = 0;
    for (usize i = 0; i < args.size(); ++i)
        if (args[i].type == target.type && args[i].index == target.index)
            targetArg = i;
    auto stub = std::make_unique<Downcall>();
    std::tie(stub->params, stub->ret) = Signature(t, type);
    stub->needsReturnBuffer = a[4] & 1;
    stub->capturedStateMask = ArgInt(a, 5);
    stub->needsTransition = a[6] & 1;
    if (stub->capturedStateMask) {
        Object* captured = abi->At<Object*>(Off(t, "jdk/internal/foreign/abi/ABIDescriptor", "capturedStateStorage"));
        Storage c = StorageOf(t, captured);
        for (usize i = 0; i < args.size(); ++i)
            if (args[i].type == c.type && args[i].index == c.index)
                stub->capturedStateArg = i32(i);
    }
    // Placeholder storages carry values the stub uses itself, such as the captured state buffer, rather than ones
    // passed on; they have no register to load.
    std::vector<Storage> passed = args;
    for (Storage& s : passed)
        if (s.type != IntegerStorage && s.type != VectorStorage && s.type != StackStorage)
            s.type = 0xff;
    stub->thunk = MakeDowncallThunk(passed, targetArg);
    if (!stub->thunk)
        return Throw(t, "java/lang/OutOfMemoryError", "no memory for a downcall stub");
    return RetLong(reinterpret_cast<i64>(stub.release()));
}

u64 FreeDowncallStub(VmThread&, const u64* a) {
    delete reinterpret_cast<Downcall*>(a[0]);
    return 1;
}

void CaptureState(i32 mask, i32* out) {
    DWORD lastError = GetLastError();
    int wsaError = WSAGetLastError();
    if (mask & 1)
        out[0] = i32(lastError);
    if (mask & 2)
        out[1] = wsaError;
    if (mask & 4)
        out[2] = errno;
}

} // namespace

u64 LinkToNative(VmThread& t, std::vector<u64>& av) {
    Object* nep = reinterpret_cast<Object*>(av.back());
    av.pop_back();
    auto* stub = reinterpret_cast<Downcall*>(
        nep->At<i64>(Off(t, "jdk/internal/foreign/abi/NativeEntryPoint", "downcallStubAddress")));
    // A critical call that may touch the heap passes a heap segment as its array and an offset into it, the offset
    // in a placeholder the thunk skips; the address goes where the array was. Nothing collects during such a call.
    for (usize i = 0; i + 1 < stub->params.size() && i + 1 < av.size(); ++i)
        if (stub->params[i] == BasicType::Object && stub->params[i + 1] == BasicType::Long) {
            av[i] = av[i] ? av[i] + av[i + 1] : av[i + 1];
            ++i;
        }
    u64 out[2] = {};
    Vm& vm = V(t);
    if (stub->needsTransition) {
        ThreadState prev = vm.EnterSafe(t);
        t.inNative = true;
        stub->thunk(av.data(), out);
        if (stub->capturedStateArg >= 0)
            CaptureState(stub->capturedStateMask, reinterpret_cast<i32*>(av[usize(stub->capturedStateArg)]));
        t.inNative = false;
        vm.LeaveSafe(t, prev);
    } else {
        stub->thunk(av.data(), out);
        if (stub->capturedStateArg >= 0)
            CaptureState(stub->capturedStateMask, reinterpret_cast<i32*>(av[usize(stub->capturedStateArg)]));
    }
    if (stub->ret == BasicType::Float || stub->ret == BasicType::Double)
        return Normalize(stub->ret, out[1]);
    return Normalize(stub->ret, out[0]);
}

namespace {

// Upcalls

struct Upcall {
    Object* target = nullptr; // a global reference
    std::vector<BasicType> params;
    BasicType ret = BasicType::Void;
};

extern "C" u64 RiftUpcall(Upcall* u, const u64* slots) {
    VmThread& t = AttachedThread();
    Vm& vm = *t.vm;
    bool relock = t.inNative;
    if (relock) {
        vm.Lock().lock();
        t.inNative = false;
    }
    std::vector<u64> args{Ret(u->target)};
    for (usize i = 0; i < u->params.size(); ++i)
        args.push_back(Normalize(u->params[i], slots[i]));
    u64 r = InvokeMethodHandle(t, "invokeBasic", Symbol{}, args.data(), u32(args.size()));
    if (t.exception) {
        // The class library catches what the target throws; anything that still escapes has nowhere to go.
        std::fprintf(stderr, "Unrecoverable uncaught exception encountered. The VM will now exit\n");
        vm.Call(t, vm.Dispatch(t.exception->klass, vm.Method("java/lang/Throwable", "printStackTrace", "()V")),
                {Ret(t.exception)});
        std::fflush(stderr);
        ExitProcess(1);
    }
    if (relock) {
        t.inNative = true;
        vm.Lock().unlock();
    }
    return r;
}

void* MakeUpcallThunk(Upcall* u, const std::vector<Storage>& args, Storage ret) {
    Assembler a;
    a.Push(Gpr::Rbp);
    a.MovRR(true, Gpr::Rbp, Gpr::Rsp);
    u32 frame = (32 + 8 * u32(args.size()) + 15) & ~15u;
    a.AluRI(Alu::Sub, true, Gpr::Rsp, i32(frame));
    for (usize i = 0; i < args.size(); ++i) {
        if (args[i].type == IntegerStorage)
            a.Store(8, At(Gpr::Rsp, 32 + i32(i * 8)), Gpr(args[i].index));
        else if (args[i].type == VectorStorage)
            a.StoreX(true, At(Gpr::Rsp, 32 + i32(i * 8)), Xmm(args[i].index));
    }
    // Stack arguments follow the return address and the caller's 32 bytes of shadow space.
    for (usize i = 0; i < args.size(); ++i)
        if (args[i].type == StackStorage) {
            a.Load64(Gpr::Rax, At(Gpr::Rbp, 16 + 32 + args[i].index));
            a.Store(8, At(Gpr::Rsp, 32 + i32(i * 8)), Gpr::Rax);
        }
    a.MovRI64(Gpr::Rcx, reinterpret_cast<i64>(u));
    a.Lea(Gpr::Rdx, At(Gpr::Rsp, 32));
    a.Call(reinterpret_cast<const void*>(&RiftUpcall));
    if (ret.type == VectorStorage)
        a.MovdToX(true, Xmm(ret.index), Gpr::Rax);
    a.MovRR(true, Gpr::Rsp, Gpr::Rbp);
    a.Pop(Gpr::Rbp);
    a.Ret();
    a.Finish();
    return Thunks().Install(a.Code());
}

std::unordered_map<void*, Upcall*>& UpcallStubs() {
    static std::unordered_map<void*, Upcall*> stubs;
    return stubs;
}

// UpcallLinker.makeUpcallStub(target, abi, callRegs, needsReturnBuffer, returnBufferSize).
u64 MakeUpcallStub(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* target = ArgRef(a, 0);
    Object* regs = ArgRef(a, 2);
    constexpr std::string_view Cr = "jdk/internal/foreign/abi/UpcallLinker$CallRegs";
    std::vector<Storage> args = StoragesOf(t, regs->At<Array*>(Off(t, Cr, "argRegs")));
    std::vector<Storage> rets = StoragesOf(t, regs->At<Array*>(Off(t, Cr, "retRegs")));
    if (a[3] & 1)
        return Throw(t, "java/lang/UnsupportedOperationException", "upcalls returning through a buffer");
    auto* u = new Upcall;
    u->target = target;
    vm.Native().GlobalRefs().push_back(target);
    std::tie(u->params, u->ret) =
        Signature(t, target->At<Object*>(Off(t, "java/lang/invoke/MethodHandle", "type")));
    void* code = MakeUpcallThunk(u, args, rets.empty() ? Storage{0xff, 0} : rets[0]);
    if (!code)
        return Throw(t, "java/lang/OutOfMemoryError", "no memory for an upcall stub");
    UpcallStubs()[code] = u;
    return RetLong(reinterpret_cast<i64>(code));
}

// The stub's code stays, as code once handed to native code may still be called; its target is released.
u64 FreeUpcallStub(VmThread& t, const u64* a) {
    auto it = UpcallStubs().find(reinterpret_cast<void*>(a[0]));
    if (it == UpcallStubs().end())
        return 0;
    std::vector<Object*>& refs = V(t).Native().GlobalRefs();
    if (auto r = std::find(refs.begin(), refs.end(), it->second->target); r != refs.end())
        refs.erase(r);
    it->second->target = nullptr;
    return 1;
}

u64 Noop(VmThread&, const u64*) { return 0; }
u64 True(VmThread&, const u64*) { return 1; }

// Fast downcalls. The class library builds every downcall handle through SharedUtils.maybeCheckCaptureSegment and
// then maybeInsertAllocator; Rift runs both itself and records the handles whose calls need no binding work: every
// argument a primitive or an address, the result a primitive, an address or nothing, and no call state captured.
// MethodHandle.bindTo of such a handle to its symbol records the bound handle too. A call of a recorded handle, from
// the interpreter or from a compiled call site's cache, goes straight to the function.

struct Pending {
    Object* handle = nullptr;
    bool critical = false;
};
thread_local Pending t_pending;

std::unordered_map<Object*, FastDowncall>& FastHandles() {
    static std::unordered_map<Object*, FastDowncall> handles;
    return handles;
}

u64 CallVirtual(VmThread& t, Object* receiver, std::string_view owner, std::string_view name, std::string_view desc,
                std::initializer_list<u64> rest = {}) {
    Vm& vm = V(t);
    std::vector<u64> args{Ret(receiver)};
    args.insert(args.end(), rest);
    return vm.Call(t, vm.Dispatch(receiver->klass, vm.Method(owner, name, desc)), args.data(), u32(args.size()));
}

bool InstanceOf(VmThread& t, Object* o, std::string_view cls) {
    Vm& vm = V(t);
    return o && vm.IsAssignable(o->klass, vm.Class(cls));
}

Object* StaticRef(VmThread& t, std::string_view cls, std::string_view field) {
    Vm& vm = V(t);
    RClass* c = vm.Class(cls);
    if (!vm.Initialize(t, c))
        return nullptr;
    return *reinterpret_cast<Object**>(vm.StaticAddress(vm.FindField(c->jc, field)));
}

Object* NewArrayOf(VmThread& t, std::string_view cls, Object* only) {
    Vm& vm = V(t);
    auto* a = static_cast<Array*>(vm.NewArray(t, vm.ArrayClass(vm.Class(cls)), 1));
    if (a)
        a->Elements<Object*>()[0] = only;
    return a;
}

// SharedUtils.maybeCheckCaptureSegment(handle, options).
u64 MaybeCheckCaptureSegment(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* handle = ArgRef(a, 0);
    Object* options = ArgRef(a, 1);
    RootScope roots(t);
    roots(handle);
    roots(options);
    constexpr std::string_view Lo = "jdk/internal/foreign/abi/LinkerOptions";
    bool captured = CallVirtual(t, options, Lo, "hasCapturedCallState", "()Z") & 1;
    if (t.exception)
        return 0;
    if (!captured) {
        bool critical = CallVirtual(t, options, Lo, "isCritical", "()Z") & 1;
        if (t.exception)
            return 0;
        t_pending = {handle, critical};
        return Ret(handle);
    }
    t_pending = {};
    Object* check = StaticRef(t, "jdk/internal/foreign/abi/SharedUtils", "MH_CHECK_CAPTURE_SEGMENT");
    Object* filters = roots(NewArrayOf(t, "java/lang/invoke/MethodHandle", check));
    if (!filters)
        return 0;
    return vm.Call(t,
                   vm.Method("java/lang/invoke/MethodHandles", "filterArguments",
                             "(Ljava/lang/invoke/MethodHandle;I[Ljava/lang/invoke/MethodHandle;)Ljava/lang/invoke/MethodHandle;"),
                   {Ret(handle), 2, Ret(filters)});
}

// The size and alignment of what an address layout points to: 0 and 1 without a target layout.
bool TargetOf(VmThread& t, Object* layout, i64& size, i64& align) {
    constexpr std::string_view Al = "java/lang/foreign/AddressLayout";
    auto* opt = reinterpret_cast<Object*>(CallVirtual(t, layout, Al, "targetLayout", "()Ljava/util/Optional;"));
    if (t.exception)
        return false;
    RootScope roots(t);
    roots(opt);
    bool empty = CallVirtual(t, opt, "java/util/Optional", "isEmpty", "()Z") & 1;
    size = 0;
    align = 1;
    if (empty)
        return !t.exception;
    auto* target = roots(reinterpret_cast<Object*>(CallVirtual(t, opt, "java/util/Optional", "get", "()Ljava/lang/Object;")));
    constexpr std::string_view Ml = "java/lang/foreign/MemoryLayout";
    size = i64(CallVirtual(t, target, Ml, "byteSize", "()J"));
    align = i64(CallVirtual(t, target, Ml, "byteAlignment", "()J"));
    return !t.exception;
}

// Records handle as a fast downcall of fd when its shape allows.
void RecordDowncall(VmThread& t, Object* handle, Object* fd, bool critical) {
    Vm& vm = V(t);
    constexpr std::string_view Fd = "java/lang/foreign/FunctionDescriptor";
    RootScope roots(t);
    roots(handle);
    roots(fd);
    auto* layouts = roots(reinterpret_cast<Object*>(CallVirtual(t, fd, Fd, "argumentLayouts", "()Ljava/util/List;")));
    if (t.exception)
        return;
    i32 count = i32(CallVirtual(t, layouts, "java/util/List", "size", "()I"));
    for (i32 i = 0; i < count && !t.exception; ++i) {
        auto* l = reinterpret_cast<Object*>(
            CallVirtual(t, layouts, "java/util/List", "get", "(I)Ljava/lang/Object;", {u64(i)}));
        if (t.exception || !InstanceOf(t, l, "java/lang/foreign/ValueLayout"))
            return;
    }
    auto* ret = roots(reinterpret_cast<Object*>(CallVirtual(t, fd, Fd, "returnLayout", "()Ljava/util/Optional;")));
    if (t.exception)
        return;
    FastDowncall f;
    f.critical = critical;
    if (!(CallVirtual(t, ret, "java/util/Optional", "isEmpty", "()Z") & 1)) {
        auto* l = roots(reinterpret_cast<Object*>(CallVirtual(t, ret, "java/util/Optional", "get", "()Ljava/lang/Object;")));
        if (t.exception || !InstanceOf(t, l, "java/lang/foreign/ValueLayout"))
            return;
        if (InstanceOf(t, l, "java/lang/foreign/AddressLayout") && !TargetOf(t, l, f.retSize, f.retAlign))
            return;
    }
    if (t.exception)
        return;
    std::tie(f.params, f.ret) = Signature(t, handle->At<Object*>(Off(t, "java/lang/invoke/MethodHandle", "type")));
    vm.Native().GlobalRefs().push_back(handle);
    FastHandles()[handle] = std::move(f);
}

// SharedUtils.maybeInsertAllocator(fd, handle).
u64 MaybeInsertAllocator(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* fd = ArgRef(a, 0);
    Object* handle = ArgRef(a, 1);
    RootScope roots(t);
    roots(fd);
    roots(handle);
    Pending pending = std::exchange(t_pending, {});
    auto* ret = roots(reinterpret_cast<Object*>(
        CallVirtual(t, fd, "java/lang/foreign/FunctionDescriptor", "returnLayout", "()Ljava/util/Optional;")));
    if (t.exception)
        return 0;
    bool group = false;
    if (!(CallVirtual(t, ret, "java/util/Optional", "isEmpty", "()Z") & 1)) {
        auto* l = reinterpret_cast<Object*>(CallVirtual(t, ret, "java/util/Optional", "get", "()Ljava/lang/Object;"));
        group = InstanceOf(t, l, "java/lang/foreign/GroupLayout");
    }
    if (t.exception)
        return 0;
    if (group)
        return Ret(handle);
    Object* allocator = StaticRef(t, "jdk/internal/foreign/abi/SharedUtils", "THROWING_ALLOCATOR");
    Object* values = roots(NewArrayOf(t, "java/lang/Object", allocator));
    if (!values)
        return 0;
    auto* result = roots(reinterpret_cast<Object*>(vm.Call(
        t,
        vm.Method("java/lang/invoke/MethodHandles", "insertArguments",
                  "(Ljava/lang/invoke/MethodHandle;I[Ljava/lang/Object;)Ljava/lang/invoke/MethodHandle;"),
        {Ret(handle), 1, Ret(values)})));
    if (t.exception)
        return 0;
    if (pending.handle == handle) {
        RecordDowncall(t, result, fd, pending.critical);
        t.exception = nullptr; // a shape Rift could not read only means the call takes the general path
    }
    return Ret(result);
}

// MethodHandle.bindTo(x).
u64 BindTo(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* self = ArgRef(a, 0);
    Object* x = ArgRef(a, 1);
    RootScope roots(t);
    roots(self);
    roots(x);
    Object* type = self->At<Object*>(Off(t, "java/lang/invoke/MethodHandle", "type"));
    auto* leading = reinterpret_cast<Object*>(
        CallVirtual(t, type, "java/lang/invoke/MethodType", "leadingReferenceParameter", "()Ljava/lang/Class;"));
    if (t.exception)
        return 0;
    x = reinterpret_cast<Object*>(CallVirtual(t, leading, "java/lang/Class", "cast", "(Ljava/lang/Object;)Ljava/lang/Object;", {Ret(x)}));
    if (t.exception)
        return 0;
    roots(x);
    auto* bound = roots(reinterpret_cast<Object*>(CallVirtual(t, self, "java/lang/invoke/MethodHandle", "bindArgumentL",
                                                              "(ILjava/lang/Object;)Ljava/lang/invoke/BoundMethodHandle;",
                                                              {0, Ret(x)})));
    if (t.exception)
        return 0;
    auto it = FastHandles().find(self);
    if (it != FastHandles().end() && !it->second.fn && x &&
        x->klass == vm.Class("jdk/internal/foreign/NativeMemorySegmentImpl")) {
        FastDowncall f = it->second;
        f.fn = reinterpret_cast<void*>(x->At<i64>(Off(t, "jdk/internal/foreign/NativeMemorySegmentImpl", "min")));
        f.params.erase(f.params.begin());
        f.matched = {};
        if (f.fn) {
            vm.Native().GlobalRefs().push_back(bound);
            FastHandles()[bound] = std::move(f);
        }
    }
    return Ret(bound);
}

} // namespace

const FastDowncall* FindFastDowncall(Object* handle) {
    auto it = FastHandles().find(handle);
    return it == FastHandles().end() ? nullptr : &it->second;
}

// The address a native segment argument passes, when its session lets this thread use it without acquiring it:
// global, automatic, or confined to this thread, and open. Anything else goes the general way.
bool FastSegmentAddress(VmThread& t, Object* segment, u64& out) {
    Vm& vm = V(t);
    static RClass* native = vm.Class("jdk/internal/foreign/NativeMemorySegmentImpl");
    static RClass* shared = vm.Class("jdk/internal/foreign/SharedSession");
    if (!segment || segment->klass != native)
        return false;
    constexpr std::string_view Ms = "jdk/internal/foreign/MemorySessionImpl";
    Object* scope = segment->At<Object*>(Off(t, "jdk/internal/foreign/AbstractMemorySegmentImpl", "scope"));
    if (!scope || scope->klass == shared || scope->At<i32>(Off(t, Ms, "state")) == -1)
        return false;
    Object* owner = scope->At<Object*>(Off(t, Ms, "owner"));
    if (owner && owner != t.javaThread)
        return false;
    out = u64(segment->At<i64>(Off(t, "jdk/internal/foreign/NativeMemorySegmentImpl", "min")));
    return true;
}

// The segment a downcall returns for address r.
Object* WrapAddress(VmThread& t, u64 r, i64 size, i64 align) {
    Vm& vm = V(t);
    return reinterpret_cast<Object*>(
        vm.Call(t, vm.Method("jdk/internal/foreign/Utils", "longToAddress", "(JJJ)Ljava/lang/foreign/MemorySegment;"),
                {r, u64(size), u64(align)}));
}

bool FastDowncallMatches(VmThread& t, Object* handle, FastDowncall& f, Symbol callDesc) {
    if (f.matched.id == callDesc.id && callDesc.id)
        return true;
    Object* want = MethodTypeOf(t, callDesc);
    if (!want || want != handle->At<Object*>(Off(t, "java/lang/invoke/MethodHandle", "type"))) {
        t.exception = nullptr;
        return false;
    }
    f.matched = callDesc;
    return true;
}

// A call of a recorded handle from the interpreter or a runtime path: false when it must go the general way.
bool TryFastDowncall(VmThread& t, Object* handle, Symbol callDesc, const u64* args, u32 argc, u64& result) {
    auto it = FastHandles().find(handle);
    if (it == FastHandles().end())
        return false;
    FastDowncall& f = it->second;
    if (argc != f.params.size() + 1 || argc > 60 || !FastDowncallMatches(t, handle, f, callDesc))
        return false;
    u64 a[64] = {};
    void* fn = f.fn;
    usize n = 0;
    for (usize i = 0; i < f.params.size(); ++i) {
        u64 v = args[i + 1];
        if (f.params[i] == BasicType::Object && !FastSegmentAddress(t, reinterpret_cast<Object*>(v), v))
            return false;
        if (!fn && i == 0) {
            if (!v)
                return false;
            fn = reinterpret_cast<void*>(v);
            continue;
        }
        a[n++] = v;
    }
    bool fp = f.ret == BasicType::Float || f.ret == BasicType::Double;
    u64 r;
    if (f.critical) {
        r = CallNativeFunction(fn, a, n, fp);
    } else {
        Vm& vm = V(t);
        ThreadState prev = vm.EnterSafe(t);
        t.inNative = true;
        r = CallNativeFunction(fn, a, n, fp);
        t.inNative = false;
        vm.LeaveSafe(t, prev);
    }
    if (f.ret == BasicType::Object) {
        result = Ret(WrapAddress(t, r, f.retSize, f.retAlign));
        return true;
    }
    // A float comes back as a double's bits from the variadic call: its low 32 bits are the float.
    result = Normalize(f.ret, r);
    return true;
}

namespace {

} // namespace

void RegisterForeignNatives(Natives& n) {
    constexpr std::string_view Nep = "jdk/internal/foreign/abi/NativeEntryPoint";
    n.Register(Nep, "registerNatives", "()V", Noop);
    n.Register(Nep, "makeDowncallStub", "", MakeDowncallStub);
    n.Register(Nep, "freeDowncallStub0", "(J)Z", FreeDowncallStub);
    n.Register("jdk/internal/foreign/abi/UpcallLinker", "registerNatives", "()V", Noop);
    n.Register("jdk/internal/foreign/abi/UpcallLinker", "makeUpcallStub", "", MakeUpcallStub);
    n.Register("jdk/internal/foreign/abi/UpcallStubs", "registerNatives", "()V", Noop);
    n.Register("jdk/internal/foreign/abi/UpcallStubs", "freeUpcallStub0", "(J)Z", FreeUpcallStub);
    n.Register("jdk/internal/vm/ForeignLinkerSupport", "isSupported0", "()Z", True);
    constexpr std::string_view Su = "jdk/internal/foreign/abi/SharedUtils";
    n.Register(Su, "maybeCheckCaptureSegment",
               "(Ljava/lang/invoke/MethodHandle;Ljdk/internal/foreign/abi/LinkerOptions;)Ljava/lang/invoke/MethodHandle;",
               MaybeCheckCaptureSegment);
    n.Register(Su, "maybeInsertAllocator",
               "(Ljava/lang/foreign/FunctionDescriptor;Ljava/lang/invoke/MethodHandle;)Ljava/lang/invoke/MethodHandle;",
               MaybeInsertAllocator);
    n.Register("java/lang/invoke/MethodHandle", "bindTo", "(Ljava/lang/Object;)Ljava/lang/invoke/MethodHandle;", BindTo);
}

} // namespace Rift::Runtime
