#pragma once

#include "Rift/Runtime/Heap.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/Natives.h"

#include <algorithm>
#include <bit>
#include <format>
#include <string>
#include <unordered_map>

namespace Rift::Runtime {

std::u16string Utf8ToUtf16(std::string_view s);
std::string Utf16ToUtf8(std::u16string_view s);

inline Vm& V(VmThread& t) { return *t.vm; }

// A call of a signature polymorphic MethodHandle method: invokeExact, invoke, invokeBasic or a linkTo* entry.
u64 InvokeMethodHandle(VmThread& t, std::string_view name, Symbol callDesc, const u64* args, u32 argc);

// Cached offset of an instance or static field by class and name.
inline u32 Off(VmThread& t, std::string_view cls, std::string_view field) {
    static std::unordered_map<std::string, u32> cache;
    std::string key = std::string(cls) + '.' + std::string(field);
    auto it = cache.find(key);
    if (it != cache.end())
        return it->second;
    Vm& vm = V(t);
    JField* f = vm.FindField(vm.U().Lookup(cls), field);
    if (!f) {
        std::fprintf(stderr, "rift: native support needs missing field %s\n", key.c_str());
        std::abort();
    }
    u32 off = vm.FieldOffset(f);
    cache.emplace(std::move(key), off);
    return off;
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
