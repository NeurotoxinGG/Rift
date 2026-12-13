#include "Rift/Lib/Core/Access.h"

#include <cstdio>
#include <cstdlib>

namespace Rift::Lib {

namespace Detail {

Layout g_layout{};
bool g_layoutReady = false;

namespace {

u32 Offset(Vm& vm, std::string_view cls, std::string_view name) {
    JField* f = vm.FindField(vm.U().Lookup(cls), name);
    if (!f) {
        std::fprintf(stderr, "rift: stdlib needs missing field %.*s.%.*s\n", int(cls.size()), cls.data(),
                     int(name.size()), name.data());
        std::abort();
    }
    return vm.FieldOffset(f);
}

} // namespace

void InitLayout() {
    Runtime::VmScope scope(*Runtime::CurrentThread);
    Vm& vm = *Runtime::CurrentThread->vm;
    Layout l;
    l.strValue = Offset(vm, "java/lang/String", "value");
    l.strCoder = Offset(vm, "java/lang/String", "coder");
    l.strHash = Offset(vm, "java/lang/String", "hash");
    l.strHashIsZero = Offset(vm, "java/lang/String", "hashIsZero");
    l.asbValue = Offset(vm, "java/lang/AbstractStringBuilder", "value");
    l.asbCoder = Offset(vm, "java/lang/AbstractStringBuilder", "coder");
    l.asbCount = Offset(vm, "java/lang/AbstractStringBuilder", "count");
    l.asbMaybeLatin1 = Offset(vm, "java/lang/AbstractStringBuilder", "maybeLatin1");
    g_layout = l;
    g_layoutReady = true;
}

} // namespace Detail

bool IsString(Object* o) { return o && o->klass == Runtime::CurrentThread->vm->wk.string; }

std::string ExternalName(const RClass* c) {
    std::string n(c->Name());
    for (char& ch : n)
        if (ch == '/')
            ch = '.';
    return n;
}

std::string_view PrimitiveName(BasicType t) {
    switch (t) {
    case BasicType::Boolean: return "boolean";
    case BasicType::Byte: return "byte";
    case BasicType::Char: return "char";
    case BasicType::Short: return "short";
    case BasicType::Int: return "int";
    case BasicType::Long: return "long";
    case BasicType::Float: return "float";
    case BasicType::Double: return "double";
    default: return "object";
    }
}

bool IsAssignable(VmThread& t, RClass* from, RClass* to) {
    if (from == to)
        return true;
    Runtime::VmScope scope(t);
    return t.vm->IsAssignable(from, to);
}

Array* NewPrimitiveArray(VmThread& t, BasicType type, i32 length) {
    Vm& vm = *t.vm;
    RClass* c = type == BasicType::Byte ? vm.wk.byteArray : type == BasicType::Char ? vm.wk.charArray : nullptr;
    if (!c) {
        Runtime::VmScope scope(t);
        c = vm.ArrayClass(vm.PrimitiveClass(type));
    }
    return vm.NewArray(t, c, length);
}

Object* NewString(VmThread& t, Array* value, u8 coder) {
    Vm& vm = *t.vm;
    Object* s = vm.New(t, vm.wk.string);
    if (!s)
        return nullptr;
    StoreRef(s, L().strValue, value);
    Field<u8>(s, L().strCoder) = coder;
    return s;
}

Object* NewLatin1(VmThread& t, const u8* chars, i32 n) {
    Array* v = NewPrimitiveArray(t, BasicType::Byte, n);
    if (!v)
        return nullptr;
    std::memcpy(Bytes(v), chars, usize(n));
    return NewString(t, v, Latin1);
}

Object* NewUtf16(VmThread& t, const char16_t* chars, i32 n) {
    Array* v = NewPrimitiveArray(t, BasicType::Byte, n * 2);
    if (!v)
        return nullptr;
    std::memcpy(Bytes(v), chars, usize(n) * 2);
    return NewString(t, v, Utf16);
}

Object* NewStringAscii(VmThread& t, std::string_view s) {
    return NewLatin1(t, reinterpret_cast<const u8*>(s.data()), i32(s.size()));
}

u64 Throw(VmThread& t, std::string_view cls, std::string_view msg) {
    Runtime::VmScope scope(t);
    t.vm->Throw(t, cls, msg);
    return 0;
}

u64 ThrowNpe(VmThread& t, std::string_view msg) { return Throw(t, "java/lang/NullPointerException", msg); }

std::string NpeCall(std::string_view method, std::string_view local) {
    return "Cannot invoke \"" + std::string(method) + "\" because \"" + std::string(local) + "\" is null";
}

std::string NpeField(std::string_view field, std::string_view local) {
    return "Cannot read field \"" + std::string(field) + "\" because \"" + std::string(local) + "\" is null";
}

u64 ThrowOob(VmThread& t, std::string_view cls, std::string_view msg) { return Throw(t, cls, msg); }

} // namespace Rift::Lib
