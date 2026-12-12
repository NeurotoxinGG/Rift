#pragma once

#include "Rift/ClassFile/Descriptor.h"

namespace Rift::HIR {

enum class Type : u8 { Void, Bool, I8, U16, I16, I32, I64, F32, F64, Ref, V256 };

constexpr bool IsInt(Type t) { return t >= Type::Bool && t <= Type::I64; }
constexpr bool IsSubInt(Type t) { return t >= Type::Bool && t <= Type::I16; }
constexpr bool IsFloat(Type t) { return t == Type::F32 || t == Type::F64; }
constexpr bool IsWide(Type t) { return t == Type::I64 || t == Type::F64; }
constexpr bool IsSigned(Type t) { return t == Type::I8 || t == Type::I16 || t == Type::I32 || t == Type::I64; }

constexpr u32 BitWidth(Type t) {
    switch (t) {
    case Type::Bool:
        return 1;
    case Type::I8:
        return 8;
    case Type::U16:
    case Type::I16:
        return 16;
    case Type::I32:
    case Type::F32:
        return 32;
    case Type::I64:
    case Type::F64:
        return 64;
    default:
        return 0;
    }
}

constexpr Type FromBasicType(BasicType b) {
    switch (b) {
    case BasicType::Void:
        return Type::Void;
    case BasicType::Boolean:
        return Type::Bool;
    case BasicType::Byte:
        return Type::I8;
    case BasicType::Char:
        return Type::U16;
    case BasicType::Short:
        return Type::I16;
    case BasicType::Int:
        return Type::I32;
    case BasicType::Long:
        return Type::I64;
    case BasicType::Float:
        return Type::F32;
    case BasicType::Double:
        return Type::F64;
    default:
        return Type::Ref;
    }
}

// The JVM operand-stack type a value of this type occupies.
constexpr Type StackType(Type t) { return IsSubInt(t) ? Type::I32 : t; }

const char* TypeName(Type t);

} // namespace Rift::HIR
