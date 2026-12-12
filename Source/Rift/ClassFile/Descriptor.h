#pragma once

#include "Rift/Support/Types.h"

#include <string_view>

namespace Rift {

enum class BasicType : u8 { Void, Boolean, Byte, Char, Short, Int, Long, Float, Double, Object, Array };

constexpr bool IsWide(BasicType t) { return t == BasicType::Long || t == BasicType::Double; }
constexpr bool IsReference(BasicType t) { return t == BasicType::Object || t == BasicType::Array; }
constexpr bool IsSubInt(BasicType t) { return t >= BasicType::Boolean && t <= BasicType::Short; }
constexpr u32 SlotCount(BasicType t) { return t == BasicType::Void ? 0 : IsWide(t) ? 2 : 1; }

u32 BasicTypeSize(BasicType t);
BasicType BasicTypeFromChar(char c);
char BasicTypeChar(BasicType t);

struct TypeDesc {
    BasicType type = BasicType::Void;
    std::string_view text;
    u32 dimensions = 0;
};

class MethodDescIterator {
public:
    explicit MethodDescIterator(std::string_view desc) : m_desc(desc), m_pos(desc.empty() ? 0 : 1) {}

    bool Next(TypeDesc& out);
    TypeDesc Return() const;
    bool Valid() const { return m_valid; }

private:
    std::string_view m_desc;
    usize m_pos;
    bool m_valid = true;
};

bool ParseFieldDescriptor(std::string_view desc, usize& pos, TypeDesc& out);
bool ParseFieldDescriptor(std::string_view desc, TypeDesc& out);
u32 ArgumentSlots(std::string_view methodDesc, bool isStatic);
u32 ArgumentCount(std::string_view methodDesc);

} // namespace Rift
