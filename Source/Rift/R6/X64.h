#pragma once

#include "Rift/Support/Types.h"

#include <vector>

namespace Rift::R6 {

enum class Gpr : u8 { Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10, R11, R12, R13, R14, R15, None = 0xff };
enum class Xmm : u8 { X0, X1, X2, X3, X4, X5, X6, X7, X8, X9, X10, X11, X12, X13, X14, X15 };

// Condition codes in x64 encoding order.
enum class Cc : u8 { O, NO, B, AE, E, NE, BE, A, S, NS, P, NP, L, GE, LE, G };

inline Cc Invert(Cc c) { return Cc(u8(c) ^ 1); }

struct Mem {
    Gpr base = Gpr::None;
    Gpr index = Gpr::None;
    u8 scale = 1;
    i32 disp = 0;
    bool rip = false; // [rip + disp32], the displacement filled in later
};

inline Mem At(Gpr base, i32 disp = 0) { return {base, Gpr::None, 1, disp}; }
inline Mem At(Gpr base, Gpr index, u8 scale, i32 disp = 0) { return {base, index, scale, disp}; }
inline Mem Rip() { return {Gpr::None, Gpr::None, 1, 0, true}; }

struct Label {
    u32 id = ~0u;
    bool Valid() const { return id != ~0u; }
};

enum class Alu : u8 { Add = 0, Or = 1, Adc = 2, Sbb = 3, And = 4, Sub = 5, Xor = 6, Cmp = 7 };
enum class Shift : u8 { Rol = 0, Ror = 1, Shl = 4, Shr = 5, Sar = 7 };
enum class Sse : u8 { Add = 0x58, Mul = 0x59, Sub = 0x5c, Min = 0x5d, Div = 0x5e, Max = 0x5f, Sqrt = 0x51 };

// x64 machine code encoder. Sizes are in bytes (1, 2, 4, 8); w64 picks REX.W for 64-bit operations.
class Assembler {
public:
    const std::vector<u8>& Code() const { return m_code; }
    std::vector<u8>& Code() { return m_code; }
    u32 Offset() const { return u32(m_code.size()); }

    Label NewLabel();
    void Bind(Label l);
    // Pads with multi-byte nops up to a multiple of bytes from the start of the code.
    void Align(u32 bytes);
    u32 LabelOffset(Label l) const { return m_labels[l.id]; }
    // Resolves every jump; call once before taking the code.
    void Finish();
    // Finish that also shortens jumps to rel8 where they reach and redoes alignment; offsets taken before it move,
    // and Moved maps them to the final code. An offset at the start of padding stays before it.
    void FinishShort();
    u32 Moved(u32 offset) const;

    void MovRR(bool w64, Gpr dst, Gpr src);
    void MovRI(Gpr dst, i64 imm);
    void MovRIKeepFlags(Gpr dst, i64 imm); // never a zeroing xor
    u32 MovRI64(Gpr dst, i64 imm);         // always a 10-byte movabs; returns the offset of the immediate
    // Sign-extending 1- and 2-byte loads extend into 32 bits unless wide.
    void Load(u8 size, bool signExtend, Gpr dst, Mem m, bool wide = true);
    void Load64(Gpr dst, Mem m) { Load(8, false, dst, m); }
    void Store(u8 size, Mem m, Gpr src);
    void StoreImm(u8 size, Mem m, i32 imm);
    void Lea(Gpr dst, Mem m);
    void Lea32(Gpr dst, Mem m);
    void MovZx(u8 fromSize, Gpr dst, Gpr src); // into 32 bits
    void MovSx(u8 fromSize, bool w64, Gpr dst, Gpr src);
    void Movsxd(Gpr dst, Gpr src);

    void AluRR(Alu op, bool w64, Gpr dst, Gpr src);
    void AluRI(Alu op, bool w64, Gpr dst, i32 imm);
    void AluRM(Alu op, bool w64, Gpr dst, Mem m);
    void AluMI(Alu op, u8 size, Mem m, i32 imm);
    void AluMR(Alu op, bool w64, Mem m, Gpr src);
    void TestRR(bool w64, Gpr a, Gpr b);
    void TestRI(bool w64, Gpr a, i32 imm);
    void TestMI8(Mem m, u8 imm);
    void ImulRR(bool w64, Gpr dst, Gpr src);
    void ImulRM(bool w64, Gpr dst, Mem m);
    void ImulRRI(bool w64, Gpr dst, Gpr src, i32 imm);
    void Idiv(bool w64, Gpr src);
    void Div(bool w64, Gpr src);   // unsigned rdx:rax / src
    void Mul1(bool w64, Gpr src);  // unsigned rdx:rax = rax * src
    void Imul1(bool w64, Gpr src); // signed rdx:rax = rax * src
    void Popcnt(bool w64, Gpr dst, Gpr src);
    void Lzcnt(bool w64, Gpr dst, Gpr src);
    void Tzcnt(bool w64, Gpr dst, Gpr src);
    void Bsr(bool w64, Gpr dst, Gpr src);
    void Bsf(bool w64, Gpr dst, Gpr src);
    void Bswap(bool w64, Gpr r);
    void SignExtendAx(bool w64); // cdq / cqo
    void Neg(bool w64, Gpr r);
    void Not(bool w64, Gpr r);
    void ShiftCl(Shift op, bool w64, Gpr r);
    void ShiftI(Shift op, bool w64, Gpr r, u8 imm);
    // BMI2 shlx/sarx/shrx: dst = src shifted by count, flags untouched.
    void ShiftX(Shift op, bool w64, Gpr dst, Gpr src, Gpr count);
    void Setcc(Cc c, Gpr r);
    void Cmov(Cc c, bool w64, Gpr dst, Gpr src);
    void Xchg(bool w64, Gpr a, Gpr b);
    void LockCmpxchg(bool w64, Mem m, Gpr src);
    void Fence();

    void Jmp(Label l);
    void CallL(Label l);
    void Jcc(Cc c, Label l);
    void JmpR(Gpr r);
    void CallR(Gpr r);
    u32 CallRip(); // call [rip + disp32]; returns the offset of the displacement
    void Call(const void* target); // through r11 when out of rel32 range is unknown: always absolute
    void Ret();
    void Push(Gpr r);
    void Pop(Gpr r);
    void Int3();
    void Ud2();

    // SSE scalar: dbl selects sd (f64) over ss (f32).
    void MovX(bool dbl, Xmm dst, Xmm src);
    void LoadX(bool dbl, Xmm dst, Mem m);
    void StoreX(bool dbl, Mem m, Xmm src);
    void SseOp(Sse op, bool dbl, Xmm dst, Xmm src);
    void Ucomi(bool dbl, Xmm a, Xmm b);
    void CvtSi2F(bool dbl, bool w64, Xmm dst, Gpr src);
    void CvttF2Si(bool dbl, bool w64, Gpr dst, Xmm src);
    void CvtF2F(bool toDbl, Xmm dst, Xmm src);
    void MovdToX(bool w64, Xmm dst, Gpr src);
    void MovdFromX(bool w64, Gpr dst, Xmm src);
    void Xorps(Xmm dst, Xmm src);
    void Orps(Xmm dst, Xmm src);
    void Andps(Xmm dst, Xmm src);
    // SSE4.1 round with mode 0 nearest-even, 1 down, 2 up, 3 toward zero; never raises inexact.
    void Round(bool dbl, Xmm dst, Xmm src, u8 mode);
    // FMA3: dst = a * b + dst.
    void Fmadd231(bool dbl, Xmm dst, Xmm a, Xmm b);
    void Fmadd231M(bool dbl, Xmm dst, Xmm a, Mem b);
    void MovupsLoad(Xmm dst, Mem m);
    void MovupsStore(Mem m, Xmm src);

    // AVX/AVX2 through VEX: pp 0 none, 1 66, 2 F3, 3 F2; map 1 0F, 2 0F38, 3 0F3A; l selects 256 bits.
    void VexRR(u8 pp, u8 map, bool w, bool l, u8 op, u8 reg, u8 vvvv, u8 rm);
    void VexRM(u8 pp, u8 map, bool w, bool l, u8 op, u8 reg, u8 vvvv, const Mem& m);
    void VOp(u8 pp, u8 map, bool l, u8 op, Xmm dst, Xmm a, Xmm b); // dst = a op b
    void VLoadU(Xmm dst, Mem m);
    void VStoreU(Mem m, Xmm src);
    void VMov(Xmm dst, Xmm src);
    void VShiftI(u8 op, u8 ext, Xmm dst, Xmm src, u8 imm); // vpsXXd/q ymm by imm8: op 0x72 dword, 0x73 qword
    void VBroadcast(bool q, bool l, Xmm dst, Xmm src);
    void VMovToX(bool w64, Xmm dst, Gpr src);
    void VMovFromX(bool w64, Gpr dst, Xmm src);
    void VPmovsxdq(Xmm dst, Xmm src);
    void VExtractHi(Xmm dst, Xmm src);
    void VInsertHi(Xmm dst, Xmm lo, Xmm hi);
    void VShufd(Xmm dst, Xmm src, u8 imm);
    void Vzeroupper();

private:
    void Byte(u8 b) { m_code.push_back(b); }
    void Bytes32(u32 v);
    void Bytes64(u64 v);
    void Rex(bool w, u8 reg, u8 index, u8 base, bool force = false);
    void RexMem(bool w, u8 reg, const Mem& m, bool force = false);
    void ModRmReg(u8 reg, u8 rm);
    void ModRmMem(u8 reg, const Mem& m);
    void OpRM(bool w, std::initializer_list<u8> opcode, u8 reg, const Mem& m, bool byteReg = false);
    void OpRR(bool w, std::initializer_list<u8> opcode, u8 reg, u8 rm, bool byteRegs = false);
    void SseRR(u8 prefix, u8 op, u8 reg, u8 rm, bool w = false);
    void SseRM(u8 prefix, u8 op, u8 reg, const Mem& m, bool w = false);

    struct Fixup {
        u32 at;    // offset of the rel32 field
        u32 label;
        u8 kind = 0; // 0 call, 1 jmp, 2 jcc
    };
    // A stretch of the code whose size changes when relaxed: a jump, or alignment padding of align bytes.
    struct Shrink {
        u32 key;   // offsets from here on lie past the stretch
        i32 delta; // bytes removed up to the end of the stretch
    };

    std::vector<u8> m_code;
    std::vector<u32> m_labels;
    std::vector<Fixup> m_fixups;
    std::vector<std::pair<u32, u32>> m_aligns; // offset, bytes
    std::vector<Shrink> m_shrinks;
};

} // namespace Rift::R6
