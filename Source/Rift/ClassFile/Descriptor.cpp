#include "Rift/ClassFile/Descriptor.h"

namespace Rift {

u32 BasicTypeSize(BasicType t) {
    switch (t) {
    case BasicType::Void:
        return 0;
    case BasicType::Boolean:
    case BasicType::Byte:
        return 1;
    case BasicType::Char:
    case BasicType::Short:
        return 2;
    case BasicType::Int:
    case BasicType::Float:
        return 4;
    case BasicType::Long:
    case BasicType::Double:
        return 8;
    case BasicType::Object:
    case BasicType::Array:
        return 4;
    }
    return 0;
}

BasicType BasicTypeFromChar(char c) {
    switch (c) {
    case 'Z':
        return BasicType::Boolean;
    case 'B':
        return BasicType::Byte;
    case 'C':
        return BasicType::Char;
    case 'S':
        return BasicType::Short;
    case 'I':
        return BasicType::Int;
    case 'J':
        return BasicType::Long;
    case 'F':
        return BasicType::Float;
    case 'D':
        return BasicType::Double;
    case 'L':
        return BasicType::Object;
    case '[':
        return BasicType::Array;
    default:
        return BasicType::Void;
    }
}

char BasicTypeChar(BasicType t) {
    static constexpr char chars[] = "VZBCSIJFDL[";
    return chars[u32(t)];
}

bool ParseFieldDescriptor(std::string_view d, usize& pos, TypeDesc& out) {
    usize start = pos;
    u32 dims = 0;
    while (pos < d.size() && d[pos] == '[')
        ++pos, ++dims;
    if (pos >= d.size() || dims > 255)
        return false;
    char c = d[pos];
    if (c == 'L') {
        usize semi = d.find(';', pos);
        if (semi == std::string_view::npos || semi == pos + 1)
            return false;
        pos = semi + 1;
    } else if (c == 'V' || BasicTypeFromChar(c) == BasicType::Void || c == '[') {
        return false;
    } else {
        ++pos;
    }
    out.text = d.substr(start, pos - start);
    out.dimensions = dims;
    out.type = dims ? BasicType::Array : BasicTypeFromChar(c);
    return true;
}

bool ParseFieldDescriptor(std::string_view d, TypeDesc& out) {
    usize pos = 0;
    return ParseFieldDescriptor(d, pos, out) && pos == d.size();
}

bool MethodDescIterator::Next(TypeDesc& out) {
    if (!m_valid || m_pos >= m_desc.size() || m_desc[0] != '(') {
        m_valid = false;
        return false;
    }
    if (m_desc[m_pos] == ')')
        return false;
    if (!ParseFieldDescriptor(m_desc, m_pos, out)) {
        m_valid = false;
        return false;
    }
    return true;
}

TypeDesc MethodDescIterator::Return() const {
    TypeDesc t;
    usize close = m_desc.rfind(')');
    if (close == std::string_view::npos || close + 1 >= m_desc.size())
        return t;
    if (m_desc[close + 1] == 'V') {
        t.text = m_desc.substr(close + 1);
        return t;
    }
    ParseFieldDescriptor(m_desc.substr(close + 1), t);
    return t;
}

u32 ArgumentSlots(std::string_view desc, bool isStatic) {
    MethodDescIterator it(desc);
    TypeDesc t;
    u32 slots = isStatic ? 0 : 1;
    while (it.Next(t))
        slots += SlotCount(t.type);
    return slots;
}

u32 ArgumentCount(std::string_view desc) {
    MethodDescIterator it(desc);
    TypeDesc t;
    u32 n = 0;
    while (it.Next(t))
        ++n;
    return n;
}

} // namespace Rift
