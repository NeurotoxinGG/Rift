#pragma once

#include "Rift/Support/Symbol.h"

#include <span>

namespace Rift {

enum class CpTag : u8 {
    Invalid = 0,
    Utf8 = 1,
    Integer = 3,
    Float = 4,
    Long = 5,
    Double = 6,
    Class = 7,
    String = 8,
    Fieldref = 9,
    Methodref = 10,
    InterfaceMethodref = 11,
    NameAndType = 12,
    MethodHandle = 15,
    MethodType = 16,
    Dynamic = 17,
    InvokeDynamic = 18,
    Module = 19,
    Package = 20,
};

enum class RefKind : u8 {
    GetField = 1,
    GetStatic,
    PutField,
    PutStatic,
    InvokeVirtual,
    InvokeStatic,
    InvokeSpecial,
    NewInvokeSpecial,
    InvokeInterface,
};

struct MemberRef {
    Symbol owner;
    Symbol name;
    Symbol desc;
    bool isInterface;
};

class ConstantPool {
public:
    u16 Count() const { return u16(m_tags.size()); }
    CpTag Tag(u16 i) const { return i < m_tags.size() ? m_tags[i] : CpTag::Invalid; }
    bool Is(u16 i, CpTag t) const { return Tag(i) == t; }

    Symbol Utf8(u16 i) const { return Is(i, CpTag::Utf8) ? Symbol{u32(m_values[i])} : Symbol{}; }
    i32 Int(u16 i) const { return i32(u32(m_values[i])); }
    // A wide constant keeps its high word in its own entry and its low word in the next, which it occupies anyway.
    i64 Long(u16 i) const { return i64(u64(m_values[i]) << 32 | m_values[i + 1]); }
    f32 Float(u16 i) const;
    f64 Double(u16 i) const;
    Symbol ClassName(u16 i) const { return Is(i, CpTag::Class) ? Utf8(Lo(i)) : Symbol{}; }
    Symbol String(u16 i) const { return Is(i, CpTag::String) ? Utf8(Lo(i)) : Symbol{}; }
    Symbol MethodType(u16 i) const { return Is(i, CpTag::MethodType) ? Utf8(Lo(i)) : Symbol{}; }
    bool NameAndType(u16 i, Symbol& name, Symbol& desc) const;
    bool Member(u16 i, MemberRef& out) const;
    bool MethodHandle(u16 i, RefKind& kind, u16& ref) const;
    bool Dynamic(u16 i, u16& bootstrap, Symbol& name, Symbol& desc) const;

    u16 Lo(u16 i) const { return u16(m_values[i]); }
    u16 Hi(u16 i) const { return u16(m_values[i] >> 16); }

    std::span<CpTag> m_tags;
    std::span<u32> m_values;
};

} // namespace Rift
