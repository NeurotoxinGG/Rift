#pragma once

#include "Rift/Runtime/Heap.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Lib/Natives/Natives.h"

#include <algorithm>
#include <bit>
#include <format>
#include <memory>
#include <string>
#include <unordered_map>

namespace Rift::Runtime {

std::u16string Utf8ToUtf16(std::string_view s);
std::string Utf16ToUtf8(std::u16string_view s);

inline Vm& V(VmThread& t) { return *t.vm; }

// A call of a signature polymorphic MethodHandle method: invokeExact, invoke, invokeBasic or a linkTo* entry.
u64 InvokeMethodHandle(VmThread& t, std::string_view name, Symbol callDesc, const u64* args, u32 argc);
// linkToNative: a downcall through the foreign linker; the last argument is the NativeEntryPoint.
u64 LinkToNative(VmThread& t, std::vector<u64>& av);
// A downcall handle whose calls go straight to the function: params are the handle's parameter types, a segment
// as Object; fn is the function when the handle is bound to its symbol, else the first parameter names it.
struct FastDowncall {
    std::vector<BasicType> params;
    BasicType ret = BasicType::Void;
    void* fn = nullptr;
    bool critical = false;
    i64 retSize = 0, retAlign = 1; // what a returned address points to
    Symbol matched{};             // a call descriptor already found equal to the handle's type
};
const FastDowncall* FindFastDowncall(Object* handle);
bool FastSegmentAddress(VmThread& t, Object* segment, u64& out);
bool FastDowncallMatches(VmThread& t, Object* handle, FastDowncall& f, Symbol callDesc);
bool TryFastDowncall(VmThread& t, Object* handle, Symbol callDesc, const u64* args, u32 argc, u64& result);
Object* WrapAddress(VmThread& t, u64 r, i64 size, i64 align);
Object* MethodTypeOf(VmThread& t, Symbol callDesc);
// Calls fn with n arguments of 64 bits each (a holds at least 64), Win64 variadic style.
u64 CallNativeFunction(void* fn, const u64* a, usize n, bool fp);
// A symbol of the syslookup library Rift provides, or null.
const void* SysLookupSymbol(std::string_view name);
// The stack of a Java thread as StackTraceElement[], or null if it has none.
Object* ThreadStackTrace(VmThread& t, Object* javaThread);
// Throws from System.arraycopy under a native frame record for it, so traces match HotSpot's.
u64 ArrayCopyFails(VmThread& t, std::string_view cls, std::string_view message = {});
// The VmThread of the calling thread, attached as a daemon if native code started it.
VmThread& AttachedThread();

// Offset of an instance or static field by class and name, looked up once per thread and name: a lookup hashes
// the names and compares them, without allocating or locking.
inline u32 Off(VmThread& t, std::string_view cls, std::string_view field) {
    struct Entry {
        std::string cls, field;
        u32 off = 0;
    };
    constexpr usize Size = 256;
    thread_local std::unique_ptr<Entry[]> table;
    if (!table)
        table = std::make_unique<Entry[]>(Size);
    u64 h = 1469598103934665603ull;
    for (char c : cls)
        h = (h ^ u8(c)) * 1099511628211ull;
    for (char c : field)
        h = (h ^ u8(c)) * 1099511628211ull;
    Entry& e = table[(h ^ h >> 29) & (Size - 1)];
    if (e.cls == cls && e.field == field)
        return e.off;
    Vm& vm = V(t);
    JField* f = vm.FindField(vm.U().Lookup(cls), field);
    if (!f) {
        std::fprintf(stderr, "rift: native support needs missing field %s.%s\n", std::string(cls).c_str(),
                     std::string(field).c_str());
        std::abort();
    }
    e.cls = cls;
    e.field = field;
    e.off = vm.FieldOffset(f);
    return e.off;
}

inline Object* Str(VmThread& t, std::string_view utf8) { return V(t).NewStringUtf8(t, utf8); }
inline std::string Utf8(VmThread& t, Object* s) { return V(t).StringUtf8(s); }

inline Array* StringArray(VmThread& t, const std::vector<std::string>& items, const std::vector<bool>* present = nullptr) {
    Vm& vm = V(t);
    RootScope roots(t);
    auto* a = static_cast<Array*>(roots(vm.NewArray(t, vm.wk.stringArray, i32(items.size()))));
    if (!a)
        return nullptr;
    for (usize i = 0; i < items.size(); ++i)
        if (!present || (*present)[i])
            a->Elements<Object*>()[i] = Str(t, items[i]);
    return a;
}

inline Object* NewDirectBuffer(VmThread& t, void* address, i64 capacity) {
    Vm& vm = V(t);
    RClass* c = vm.Class("java/nio/DirectByteBuffer");
    if (!vm.Initialize(t, c))
        return nullptr;
    RootScope roots(t);
    Object* b = roots(vm.New(t, c));
    vm.Call(t, vm.Method("java/nio/DirectByteBuffer", "<init>", "(JJ)V"),
            {reinterpret_cast<u64>(b), reinterpret_cast<u64>(address), u64(capacity)});
    return t.exception ? nullptr : b;
}

inline u64 Throw(VmThread& t, std::string_view cls, std::string_view msg = {}) {
    VmScope scope(t);
    V(t).Throw(t, cls, msg);
    return 0;
}

} // namespace Rift::Runtime
