#include "Rift/ClassFile/ConstantPool.h"

#include <bit>

namespace Rift {

f32 ConstantPool::Float(u16 i) const { return std::bit_cast<f32>(u32(m_values[i])); }
f64 ConstantPool::Double(u16 i) const { return std::bit_cast<f64>(m_values[i]); }

bool ConstantPool::NameAndType(u16 i, Symbol& name, Symbol& desc) const {
    if (!Is(i, CpTag::NameAndType))
        return false;
    name = Utf8(Lo(i));
    desc = Utf8(Hi(i));
    return name && desc;
}

bool ConstantPool::Member(u16 i, MemberRef& out) const {
    CpTag t = Tag(i);
    if (t != CpTag::Fieldref && t != CpTag::Methodref && t != CpTag::InterfaceMethodref)
        return false;
    out.owner = ClassName(Lo(i));
    out.isInterface = t == CpTag::InterfaceMethodref;
    return out.owner && NameAndType(Hi(i), out.name, out.desc);
}

bool ConstantPool::MethodHandle(u16 i, RefKind& kind, u16& ref) const {
    if (!Is(i, CpTag::MethodHandle))
        return false;
    kind = RefKind(Lo(i));
    ref = Hi(i);
    return u8(kind) >= 1 && u8(kind) <= 9;
}

bool ConstantPool::Dynamic(u16 i, u16& bootstrap, Symbol& name, Symbol& desc) const {
    CpTag t = Tag(i);
    if (t != CpTag::Dynamic && t != CpTag::InvokeDynamic)
        return false;
    bootstrap = Lo(i);
    return NameAndType(Hi(i), name, desc);
}

} // namespace Rift
