#include "Rift/ClassFile/Opcodes.h"

namespace Rift {

const char* BytecodeName(Bc op) {
    switch (op) {
#define X(name, code, len)                                                                                             \
    case Bc::name:                                                                                                     \
        return #name;
        RIFT_FOR_EACH_BYTECODE(X)
#undef X
    }
    return "<invalid>";
}

static u32 ReadU4(const u8* p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }

u32 InstructionLength(const u8* code, u32 pc, u32 codeLength) {
    u8 op = code[pc];
    if (op > u8(Bc::JsrW))
        return 0;
    if (u32 len = BytecodeLength[op])
        return pc + len <= codeLength ? len : 0;
    if (op == u8(Bc::Wide)) {
        if (pc + 1 >= codeLength)
            return 0;
        u32 len = code[pc + 1] == u8(Bc::IInc) ? 6 : 4;
        return pc + len <= codeLength ? len : 0;
    }
    u32 base = (pc + 4) & ~3u;
    if (base + 8 > codeLength)
        return 0;
    if (op == u8(Bc::TableSwitch)) {
        if (base + 12 > codeLength)
            return 0;
        i32 lo = i32(ReadU4(code + base + 4));
        i32 hi = i32(ReadU4(code + base + 8));
        if (hi < lo)
            return 0;
        u64 end = base + 12 + (u64(i64(hi) - lo) + 1) * 4;
        return end <= codeLength ? u32(end - pc) : 0;
    }
    u32 n = ReadU4(code + base + 4);
    u64 end = base + 8 + u64(n) * 8;
    return end <= codeLength ? u32(end - pc) : 0;
}

} // namespace Rift
