#include "Rift/HIR/Opcode.h"
#include "Rift/HIR/Type.h"

namespace Rift::HIR {

const char* TypeName(Type t) {
    static constexpr const char* names[] = {"void", "bool", "i8", "u16", "i16", "i32", "i64", "f32", "f64", "ref", "v256"};
    return names[u8(t)];
}

const char* OpName(Op op) {
    static constexpr const char* names[] = {
#define X(name, flags) #name,
#include "Rift/HIR/Opcodes.def"
#undef X
    };
    return names[u8(op)];
}

const char* CondName(Cond c) {
    static constexpr const char* names[] = {"eq", "ne", "lt", "ge", "gt", "le", "below", "aboveeq", "above", "beloweq"};
    return names[u8(c)];
}

} // namespace Rift::HIR
