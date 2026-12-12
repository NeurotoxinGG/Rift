#pragma once

#include "Rift/Support/Types.h"

namespace Rift {

#define RIFT_FOR_EACH_BYTECODE(X)                                                                                      \
    X(Nop, 0x00, 1) X(AConstNull, 0x01, 1) X(IConstM1, 0x02, 1) X(IConst0, 0x03, 1) X(IConst1, 0x04, 1)               \
    X(IConst2, 0x05, 1) X(IConst3, 0x06, 1) X(IConst4, 0x07, 1) X(IConst5, 0x08, 1) X(LConst0, 0x09, 1)               \
    X(LConst1, 0x0a, 1) X(FConst0, 0x0b, 1) X(FConst1, 0x0c, 1) X(FConst2, 0x0d, 1) X(DConst0, 0x0e, 1)               \
    X(DConst1, 0x0f, 1) X(BIPush, 0x10, 2) X(SIPush, 0x11, 3) X(Ldc, 0x12, 2) X(LdcW, 0x13, 3) X(Ldc2W, 0x14, 3)       \
    X(ILoad, 0x15, 2) X(LLoad, 0x16, 2) X(FLoad, 0x17, 2) X(DLoad, 0x18, 2) X(ALoad, 0x19, 2) X(ILoad0, 0x1a, 1)       \
    X(ILoad1, 0x1b, 1) X(ILoad2, 0x1c, 1) X(ILoad3, 0x1d, 1) X(LLoad0, 0x1e, 1) X(LLoad1, 0x1f, 1)                     \
    X(LLoad2, 0x20, 1) X(LLoad3, 0x21, 1) X(FLoad0, 0x22, 1) X(FLoad1, 0x23, 1) X(FLoad2, 0x24, 1)                     \
    X(FLoad3, 0x25, 1) X(DLoad0, 0x26, 1) X(DLoad1, 0x27, 1) X(DLoad2, 0x28, 1) X(DLoad3, 0x29, 1)                     \
    X(ALoad0, 0x2a, 1) X(ALoad1, 0x2b, 1) X(ALoad2, 0x2c, 1) X(ALoad3, 0x2d, 1) X(IALoad, 0x2e, 1)                     \
    X(LALoad, 0x2f, 1) X(FALoad, 0x30, 1) X(DALoad, 0x31, 1) X(AALoad, 0x32, 1) X(BALoad, 0x33, 1)                     \
    X(CALoad, 0x34, 1) X(SALoad, 0x35, 1) X(IStore, 0x36, 2) X(LStore, 0x37, 2) X(FStore, 0x38, 2)                     \
    X(DStore, 0x39, 2) X(AStore, 0x3a, 2) X(IStore0, 0x3b, 1) X(IStore1, 0x3c, 1) X(IStore2, 0x3d, 1)                  \
    X(IStore3, 0x3e, 1) X(LStore0, 0x3f, 1) X(LStore1, 0x40, 1) X(LStore2, 0x41, 1) X(LStore3, 0x42, 1)                \
    X(FStore0, 0x43, 1) X(FStore1, 0x44, 1) X(FStore2, 0x45, 1) X(FStore3, 0x46, 1) X(DStore0, 0x47, 1)                \
    X(DStore1, 0x48, 1) X(DStore2, 0x49, 1) X(DStore3, 0x4a, 1) X(AStore0, 0x4b, 1) X(AStore1, 0x4c, 1)                \
    X(AStore2, 0x4d, 1) X(AStore3, 0x4e, 1) X(IAStore, 0x4f, 1) X(LAStore, 0x50, 1) X(FAStore, 0x51, 1)                \
    X(DAStore, 0x52, 1) X(AAStore, 0x53, 1) X(BAStore, 0x54, 1) X(CAStore, 0x55, 1) X(SAStore, 0x56, 1)                \
    X(Pop, 0x57, 1) X(Pop2, 0x58, 1) X(Dup, 0x59, 1) X(DupX1, 0x5a, 1) X(DupX2, 0x5b, 1) X(Dup2, 0x5c, 1)              \
    X(Dup2X1, 0x5d, 1) X(Dup2X2, 0x5e, 1) X(Swap, 0x5f, 1) X(IAdd, 0x60, 1) X(LAdd, 0x61, 1) X(FAdd, 0x62, 1)          \
    X(DAdd, 0x63, 1) X(ISub, 0x64, 1) X(LSub, 0x65, 1) X(FSub, 0x66, 1) X(DSub, 0x67, 1) X(IMul, 0x68, 1)              \
    X(LMul, 0x69, 1) X(FMul, 0x6a, 1) X(DMul, 0x6b, 1) X(IDiv, 0x6c, 1) X(LDiv, 0x6d, 1) X(FDiv, 0x6e, 1)              \
    X(DDiv, 0x6f, 1) X(IRem, 0x70, 1) X(LRem, 0x71, 1) X(FRem, 0x72, 1) X(DRem, 0x73, 1) X(INeg, 0x74, 1)              \
    X(LNeg, 0x75, 1) X(FNeg, 0x76, 1) X(DNeg, 0x77, 1) X(IShl, 0x78, 1) X(LShl, 0x79, 1) X(IShr, 0x7a, 1)              \
    X(LShr, 0x7b, 1) X(IUShr, 0x7c, 1) X(LUShr, 0x7d, 1) X(IAnd, 0x7e, 1) X(LAnd, 0x7f, 1) X(IOr, 0x80, 1)             \
    X(LOr, 0x81, 1) X(IXor, 0x82, 1) X(LXor, 0x83, 1) X(IInc, 0x84, 3) X(I2L, 0x85, 1) X(I2F, 0x86, 1)                 \
    X(I2D, 0x87, 1) X(L2I, 0x88, 1) X(L2F, 0x89, 1) X(L2D, 0x8a, 1) X(F2I, 0x8b, 1) X(F2L, 0x8c, 1)                    \
    X(F2D, 0x8d, 1) X(D2I, 0x8e, 1) X(D2L, 0x8f, 1) X(D2F, 0x90, 1) X(I2B, 0x91, 1) X(I2C, 0x92, 1)                    \
    X(I2S, 0x93, 1) X(LCmp, 0x94, 1) X(FCmpL, 0x95, 1) X(FCmpG, 0x96, 1) X(DCmpL, 0x97, 1) X(DCmpG, 0x98, 1)           \
    X(IfEq, 0x99, 3) X(IfNe, 0x9a, 3) X(IfLt, 0x9b, 3) X(IfGe, 0x9c, 3) X(IfGt, 0x9d, 3) X(IfLe, 0x9e, 3)              \
    X(IfICmpEq, 0x9f, 3) X(IfICmpNe, 0xa0, 3) X(IfICmpLt, 0xa1, 3) X(IfICmpGe, 0xa2, 3) X(IfICmpGt, 0xa3, 3)           \
    X(IfICmpLe, 0xa4, 3) X(IfACmpEq, 0xa5, 3) X(IfACmpNe, 0xa6, 3) X(Goto, 0xa7, 3) X(Jsr, 0xa8, 3) X(Ret, 0xa9, 2)    \
    X(TableSwitch, 0xaa, 0) X(LookupSwitch, 0xab, 0) X(IReturn, 0xac, 1) X(LReturn, 0xad, 1) X(FReturn, 0xae, 1)       \
    X(DReturn, 0xaf, 1) X(AReturn, 0xb0, 1) X(Return, 0xb1, 1) X(GetStatic, 0xb2, 3) X(PutStatic, 0xb3, 3)             \
    X(GetField, 0xb4, 3) X(PutField, 0xb5, 3) X(InvokeVirtual, 0xb6, 3) X(InvokeSpecial, 0xb7, 3)                      \
    X(InvokeStatic, 0xb8, 3) X(InvokeInterface, 0xb9, 5) X(InvokeDynamic, 0xba, 5) X(New, 0xbb, 3)                     \
    X(NewArray, 0xbc, 2) X(ANewArray, 0xbd, 3) X(ArrayLength, 0xbe, 1) X(AThrow, 0xbf, 1) X(CheckCast, 0xc0, 3)        \
    X(InstanceOf, 0xc1, 3) X(MonitorEnter, 0xc2, 1) X(MonitorExit, 0xc3, 1) X(Wide, 0xc4, 0)                           \
    X(MultiANewArray, 0xc5, 4) X(IfNull, 0xc6, 3) X(IfNonNull, 0xc7, 3) X(GotoW, 0xc8, 5) X(JsrW, 0xc9, 5)

enum class Bc : u8 {
#define X(name, code, len) name = code,
    RIFT_FOR_EACH_BYTECODE(X)
#undef X
};

inline constexpr u8 BytecodeLength[256] = {
#define X(name, code, len) len,
    RIFT_FOR_EACH_BYTECODE(X)
#undef X
};

const char* BytecodeName(Bc op);

u32 InstructionLength(const u8* code, u32 pc, u32 codeLength);

enum class ArrayTypeCode : u8 { Boolean = 4, Char = 5, Float = 6, Double = 7, Byte = 8, Short = 9, Int = 10, Long = 11 };

} // namespace Rift
