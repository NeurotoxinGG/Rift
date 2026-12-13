#include "Rift/ClassFile/ClassWriter.h"

#include "Rift/ClassFile/ClassFile.h"
#include "Rift/Support/Assert.h"

#include <bit>
#include <cstring>

namespace Rift {

namespace {

void Put2(std::vector<u8>& out, u16 v) {
    out.push_back(u8(v >> 8));
    out.push_back(u8(v));
}

void Put4(std::vector<u8>& out, u32 v) {
    Put2(out, u16(v >> 16));
    Put2(out, u16(v));
}

struct Wrapper {
    BasicType type;
    const char* name;
    const char* unbox;
    const char* boxDesc;
    const char* unboxDesc;
};

constexpr Wrapper Wrappers[] = {
    {BasicType::Boolean, "java/lang/Boolean", "booleanValue", "(Z)Ljava/lang/Boolean;", "()Z"},
    {BasicType::Byte, "java/lang/Byte", "byteValue", "(B)Ljava/lang/Byte;", "()B"},
    {BasicType::Char, "java/lang/Character", "charValue", "(C)Ljava/lang/Character;", "()C"},
    {BasicType::Short, "java/lang/Short", "shortValue", "(S)Ljava/lang/Short;", "()S"},
    {BasicType::Int, "java/lang/Integer", "intValue", "(I)Ljava/lang/Integer;", "()I"},
    {BasicType::Long, "java/lang/Long", "longValue", "(J)Ljava/lang/Long;", "()J"},
    {BasicType::Float, "java/lang/Float", "floatValue", "(F)Ljava/lang/Float;", "()F"},
    {BasicType::Double, "java/lang/Double", "doubleValue", "(D)Ljava/lang/Double;", "()D"},
};

const Wrapper* WrapperOf(BasicType t) {
    for (const Wrapper& w : Wrappers)
        if (w.type == t)
            return &w;
    return nullptr;
}

const Wrapper* WrapperNamed(std::string_view className) {
    for (const Wrapper& w : Wrappers)
        if (className == w.name)
            return &w;
    return nullptr;
}

std::string_view ClassOfDesc(std::string_view desc) {
    if (desc.size() > 2 && desc[0] == 'L')
        return desc.substr(1, desc.size() - 2);
    return desc;
}

i32 DescSlots(std::string_view desc, bool withReturn) {
    MethodDescIterator it(desc);
    TypeDesc t;
    i32 n = 0;
    while (it.Next(t))
        n += i32(SlotCount(t.type));
    return withReturn ? i32(SlotCount(it.Return().type)) - n : -n;
}

// Primitive widening order for JLS 5.1.2.
int Rank(BasicType t) {
    switch (t) {
    case BasicType::Byte:
        return 1;
    case BasicType::Short:
    case BasicType::Char:
        return 2;
    case BasicType::Int:
        return 3;
    case BasicType::Long:
        return 4;
    case BasicType::Float:
        return 5;
    case BasicType::Double:
        return 6;
    default:
        return 0;
    }
}

} // namespace

CodeWriter::Label CodeWriter::NewLabel() {
    m_labels.push_back(NoIndex);
    return {u32(m_labels.size() - 1)};
}

void CodeWriter::Bind(Label l) { m_labels[l.id] = u32(m_code.size()); }

void CodeWriter::Op(Bc op, i32 delta) {
    U1(u8(op));
    Adjust(delta);
}

void CodeWriter::Branch(Bc op, Label target) {
    u32 at = u32(m_code.size());
    i32 delta = op == Bc::Goto ? 0 : (op >= Bc::IfICmpEq && op <= Bc::IfACmpNe) ? -2 : -1;
    Op(op, delta);
    m_fixups.push_back({at, target.id});
    U2(0);
}

void CodeWriter::PushInt(i32 v) {
    if (v >= -1 && v <= 5)
        Op(Bc(u8(Bc::IConst0) + v), 1);
    else if (v >= -128 && v <= 127) {
        Op(Bc::BIPush, 1);
        U1(u8(i8(v)));
    } else if (v >= -32768 && v <= 32767) {
        Op(Bc::SIPush, 1);
        U2(u16(i16(v)));
    } else
        Ldc(m_cw.Int(v), false);
}

void CodeWriter::PushString(std::string_view s) { Ldc(m_cw.String(s), false); }

void CodeWriter::PushLong(i64 v) {
    if (v == 0 || v == 1)
        Op(Bc(u8(Bc::LConst0) + v), 2);
    else
        Ldc(m_cw.Long(v), true);
}

void CodeWriter::PushFloat(f32 v) {
    if (std::bit_cast<u32>(v) == 0 || v == 1.0f || v == 2.0f)
        Op(Bc(u8(Bc::FConst0) + i32(v)), 1);
    else
        Ldc(m_cw.Float(v), false);
}

void CodeWriter::PushDouble(f64 v) {
    if (std::bit_cast<u64>(v) == 0 || v == 1.0)
        Op(Bc(u8(Bc::DConst0) + i32(v)), 2);
    else
        Ldc(m_cw.Double(v), true);
}

void CodeWriter::Ldc(u16 index, bool wide) {
    if (wide) {
        Op(Bc::Ldc2W, 2);
        U2(index);
    } else if (index < 256) {
        Op(Bc::Ldc, 1);
        U1(u8(index));
    } else {
        Op(Bc::LdcW, 1);
        U2(index);
    }
}

void CodeWriter::Load(BasicType t, u16 slot) {
    Bc op;
    switch (t) {
    case BasicType::Long:
        op = Bc::LLoad;
        break;
    case BasicType::Float:
        op = Bc::FLoad;
        break;
    case BasicType::Double:
        op = Bc::DLoad;
        break;
    case BasicType::Object:
    case BasicType::Array:
        op = Bc::ALoad;
        break;
    default:
        op = Bc::ILoad;
        break;
    }
    if (slot > 255) {
        Op(Bc::Wide, 0);
        Op(op, i32(SlotCount(t)));
        U2(slot);
    } else {
        Op(op, i32(SlotCount(t)));
        U1(u8(slot));
    }
}

void CodeWriter::Store(BasicType t, u16 slot) {
    Bc op;
    switch (t) {
    case BasicType::Long:
        op = Bc::LStore;
        break;
    case BasicType::Float:
        op = Bc::FStore;
        break;
    case BasicType::Double:
        op = Bc::DStore;
        break;
    case BasicType::Object:
    case BasicType::Array:
        op = Bc::AStore;
        break;
    default:
        op = Bc::IStore;
        break;
    }
    if (slot > 255) {
        Op(Bc::Wide, 0);
        Op(op, -i32(SlotCount(t)));
        U2(slot);
    } else {
        Op(op, -i32(SlotCount(t)));
        U1(u8(slot));
    }
}

void CodeWriter::Return(BasicType t) {
    switch (t) {
    case BasicType::Void:
        Op(Bc::Return, 0);
        break;
    case BasicType::Long:
        Op(Bc::LReturn, -2);
        break;
    case BasicType::Float:
        Op(Bc::FReturn, -1);
        break;
    case BasicType::Double:
        Op(Bc::DReturn, -2);
        break;
    case BasicType::Object:
    case BasicType::Array:
        Op(Bc::AReturn, -1);
        break;
    default:
        Op(Bc::IReturn, -1);
        break;
    }
    m_depth = 0;
}

void CodeWriter::Invoke(Bc op, std::string_view owner, std::string_view name, std::string_view desc, bool isInterface) {
    u16 ref = m_cw.MethodRef(owner, name, desc, isInterface || op == Bc::InvokeInterface);
    i32 delta = DescSlots(desc, true) - (op == Bc::InvokeStatic ? 0 : 1);
    Op(op, delta);
    U2(ref);
    if (op == Bc::InvokeInterface) {
        U1(u8(1 - DescSlots(desc, false)));
        U1(0);
    }
}

void CodeWriter::Field(Bc op, std::string_view owner, std::string_view name, std::string_view desc) {
    TypeDesc t;
    ParseFieldDescriptor(desc, t);
    i32 size = i32(SlotCount(t.type));
    i32 delta = op == Bc::GetStatic ? size : op == Bc::PutStatic ? -size : op == Bc::GetField ? size - 1 : -size - 1;
    Op(op, delta);
    U2(m_cw.FieldRef(owner, name, desc));
}

void CodeWriter::TypeOp(Bc op, std::string_view className) {
    Op(op, op == Bc::New ? 1 : 0);
    U2(m_cw.Class(className));
}

void CodeWriter::Box(BasicType t) {
    const Wrapper* w = WrapperOf(t);
    Invoke(Bc::InvokeStatic, w->name, "valueOf", w->boxDesc);
}

void CodeWriter::Unbox(BasicType t, std::string_view wrapper) {
    const Wrapper* src = WrapperNamed(wrapper);
    if (!src) {
        src = WrapperOf(t);
        TypeOp(Bc::CheckCast, src->name);
    }
    Invoke(Bc::InvokeVirtual, src->name, src->unbox, src->unboxDesc);
    if (src->type != t)
        Convert({src->type, {}, 0}, {t, {}, 0});
}

bool CodeWriter::Convert(const TypeDesc& from, const TypeDesc& to) {
    BasicType f = from.type, t = to.type;
    if (IsReference(f) && IsReference(t)) {
        if (from.text != to.text && to.text != "Ljava/lang/Object;")
            TypeOp(Bc::CheckCast, ClassOfDesc(to.text));
        return true;
    }
    if (!IsReference(f) && IsReference(t)) {
        if (f == BasicType::Void)
            return false;
        Box(f);
        return true;
    }
    if (IsReference(f) && !IsReference(t)) {
        Unbox(t, ClassOfDesc(from.text));
        return true;
    }
    if (f == t || (IsSubInt(f) && t == BasicType::Int) || (f == BasicType::Byte && t == BasicType::Short))
        return true;
    auto i2 = [&](BasicType to) {
        switch (to) {
        case BasicType::Long:
            Op(Bc::I2L, 1);
            return true;
        case BasicType::Float:
            Op(Bc::I2F, 0);
            return true;
        case BasicType::Double:
            Op(Bc::I2D, 1);
            return true;
        default:
            return false;
        }
    };
    switch (f) {
    case BasicType::Byte:
    case BasicType::Short:
    case BasicType::Char:
    case BasicType::Int:
        return i2(t);
    case BasicType::Long:
        if (t == BasicType::Float)
            return Op(Bc::L2F, -1), true;
        if (t == BasicType::Double)
            return Op(Bc::L2D, 0), true;
        return false;
    case BasicType::Float:
        if (t == BasicType::Double)
            return Op(Bc::F2D, 1), true;
        return false;
    default:
        return false;
    }
}

bool CodeWriter::Finish() {
    for (auto [at, label] : m_fixups) {
        u32 target = m_labels[label];
        if (target == NoIndex)
            return false;
        i32 off = i32(target) - i32(at);
        if (off < -32768 || off > 32767)
            return false;
        m_code[at + 1] = u8(u16(off) >> 8);
        m_code[at + 2] = u8(off);
    }
    return true;
}

ClassWriter::ClassWriter(std::string_view name, std::string_view super, u16 access) : m_name(name), m_access(access) {
    m_this = Class(name);
    m_super = Class(super);
}

u16 ClassWriter::Add(CpTag tag, std::string key, const std::vector<u8>& payload) {
    key.insert(key.begin(), char(tag));
    if (auto it = m_poolIndex.find(key); it != m_poolIndex.end())
        return it->second;
    u16 index = m_poolCount;
    m_pool.push_back(u8(tag));
    m_pool.insert(m_pool.end(), payload.begin(), payload.end());
    m_poolCount += (tag == CpTag::Long || tag == CpTag::Double) ? 2 : 1;
    m_poolIndex.emplace(std::move(key), index);
    return index;
}

u16 ClassWriter::Utf8(std::string_view s) {
    std::vector<u8> p;
    Put2(p, u16(s.size()));
    p.insert(p.end(), s.begin(), s.end());
    return Add(CpTag::Utf8, std::string(s), p);
}

u16 ClassWriter::Class(std::string_view name) {
    std::vector<u8> p;
    Put2(p, Utf8(name));
    return Add(CpTag::Class, std::string(name), p);
}

u16 ClassWriter::String(std::string_view s) {
    std::vector<u8> p;
    Put2(p, Utf8(s));
    return Add(CpTag::String, std::string(s), p);
}

u16 ClassWriter::Int(i32 v) {
    std::vector<u8> p;
    Put4(p, u32(v));
    return Add(CpTag::Integer, std::to_string(v), p);
}

u16 ClassWriter::Long(i64 v) {
    std::vector<u8> p;
    Put4(p, u32(u64(v) >> 32));
    Put4(p, u32(v));
    return Add(CpTag::Long, std::to_string(v), p);
}

u16 ClassWriter::Float(f32 v) {
    std::vector<u8> p;
    Put4(p, std::bit_cast<u32>(v));
    return Add(CpTag::Float, std::to_string(std::bit_cast<u32>(v)), p);
}

u16 ClassWriter::Double(f64 v) {
    std::vector<u8> p;
    u64 bits = std::bit_cast<u64>(v);
    Put4(p, u32(bits >> 32));
    Put4(p, u32(bits));
    return Add(CpTag::Double, std::to_string(bits), p);
}

u16 ClassWriter::NameAndType(std::string_view name, std::string_view desc) {
    std::vector<u8> p;
    Put2(p, Utf8(name));
    Put2(p, Utf8(desc));
    return Add(CpTag::NameAndType, std::string(name) + ' ' + std::string(desc), p);
}

u16 ClassWriter::FieldRef(std::string_view owner, std::string_view name, std::string_view desc) {
    std::vector<u8> p;
    Put2(p, Class(owner));
    Put2(p, NameAndType(name, desc));
    return Add(CpTag::Fieldref, std::string(owner) + '.' + std::string(name) + ' ' + std::string(desc), p);
}

u16 ClassWriter::MethodRef(std::string_view owner, std::string_view name, std::string_view desc, bool isInterface) {
    std::vector<u8> p;
    Put2(p, Class(owner));
    Put2(p, NameAndType(name, desc));
    return Add(isInterface ? CpTag::InterfaceMethodref : CpTag::Methodref,
               std::string(owner) + '.' + std::string(name) + ' ' + std::string(desc), p);
}

void ClassWriter::AddField(u16 access, std::string_view name, std::string_view desc) {
    m_fields.push_back({access, Utf8(name), Utf8(desc), {}, 0});
}

CodeWriter& ClassWriter::BeginMethod(u16 access, std::string_view name, std::string_view desc) {
    RIFT_ASSERT(!m_code);
    m_methods.push_back({access, Utf8(name), Utf8(desc), {}, 0});
    m_codes.push_back(std::make_unique<CodeWriter>(*this));
    m_code = m_codes.back().get();
    return *m_code;
}

void ClassWriter::EndMethod(u16 maxLocals) {
    CodeWriter& c = *m_code;
    c.Finish();
    std::vector<u8>& a = m_methods.back().attributes;
    Put2(a, Utf8("Code"));
    Put4(a, u32(12 + c.m_code.size()));
    Put2(a, c.MaxStack());
    Put2(a, maxLocals);
    Put4(a, u32(c.m_code.size()));
    a.insert(a.end(), c.m_code.begin(), c.m_code.end());
    Put2(a, 0);
    Put2(a, 0);
    m_methods.back().attributeCount = 1;
    m_code = nullptr;
}

void ClassWriter::AddAbstractMethod(u16 access, std::string_view name, std::string_view desc) {
    m_methods.push_back({u16(access | AccAbstract), Utf8(name), Utf8(desc), {}, 0});
}

std::vector<u8> ClassWriter::Finish() {
    std::vector<u8> out;
    out.reserve(m_pool.size() + 256);
    Put4(out, 0xCAFEBABE);
    Put2(out, 0);
    Put2(out, 52);
    Put2(out, m_poolCount);
    out.insert(out.end(), m_pool.begin(), m_pool.end());
    Put2(out, m_access);
    Put2(out, m_this);
    Put2(out, m_super);
    Put2(out, u16(m_interfaces.size()));
    for (u16 i : m_interfaces)
        Put2(out, i);
    auto members = [&](const std::vector<Member>& list) {
        Put2(out, u16(list.size()));
        for (const Member& m : list) {
            Put2(out, m.access);
            Put2(out, m.name);
            Put2(out, m.desc);
            Put2(out, m.attributeCount);
            out.insert(out.end(), m.attributes.begin(), m.attributes.end());
        }
    };
    members(m_fields);
    members(m_methods);
    Put2(out, 0);
    return out;
}

} // namespace Rift
