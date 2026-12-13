#include "Rift/R6/X64.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace Rift::R6 {

namespace {

u8 Low(u8 r) { return r & 7; }
u8 Ext(u8 r) { return (r >> 3) & 1; }
u8 R(Gpr g) { return u8(g); }
u8 R(Xmm x) { return u8(x); }

u8 ScaleBits(u8 scale) {
    switch (scale) {
    case 2:
        return 1;
    case 4:
        return 2;
    case 8:
        return 3;
    default:
        return 0;
    }
}

bool FitsI8(i64 v) { return v >= -128 && v <= 127; }

} // namespace

Label Assembler::NewLabel() {
    m_labels.push_back(~0u);
    return Label{u32(m_labels.size() - 1)};
}

void Assembler::Bind(Label l) { m_labels[l.id] = Offset(); }

void Assembler::Finish() {
    for (const Fixup& f : m_fixups) {
        i32 rel = i32(m_labels[f.label]) - i32(f.at + 4);
        std::memcpy(m_code.data() + f.at, &rel, 4);
    }
    m_fixups.clear();
    m_aligns.clear();
}

void Assembler::FinishShort() {
    struct Item {
        u32 start, size, align; // align 0 for a jump
        u32 label;
        bool jcc;
        u8 cc;
        u32 newStart = 0, newSize = 0;
        bool shortForm = true;
        bool dead = false;
    };
    std::vector<Item> items;
    for (const Fixup& f : m_fixups) {
        if (f.kind == 1)
            items.push_back({f.at - 1, 5, 0, f.label, false, 0});
        else if (f.kind == 2)
            items.push_back({f.at - 2, 6, 0, f.label, true, u8(m_code[f.at - 1] & 15)});
    }
    for (auto [at, bytes] : m_aligns) {
        u32 pad = (bytes - at % bytes) % bytes;
        items.push_back({at, pad, bytes, ~0u, false, 0});
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        return a.start < b.start || (a.start == b.start && a.align > b.align);
    });
    // A jump to a jump goes straight to the final target.
    std::unordered_map<u32, u32> jmpAt;
    for (u32 i = 0; i < items.size(); ++i)
        if (!items[i].align && !items[i].jcc)
            jmpAt[items[i].start] = i;
    for (u32 i = 0; i < items.size(); ++i) {
        Item& it = items[i];
        if (it.align)
            continue;
        for (int hops = 0; hops < 8; ++hops) {
            auto j = jmpAt.find(m_labels[it.label]);
            if (j == jmpAt.end() || j->second == i || items[j->second].label == it.label)
                break;
            it.label = items[j->second].label;
        }
    }
    std::unordered_set<u32> targeted;
    for (const Item& it : items)
        if (!it.align)
            targeted.insert(m_labels[it.label]);
    for (const Fixup& f : m_fixups)
        if (f.kind == 0)
            targeted.insert(m_labels[f.label]);
    for (usize i = 0; i < items.size(); ++i) {
        Item& it = items[i];
        if (it.align)
            continue;
        // A jump to the instruction after it does nothing.
        if (m_labels[it.label] == it.start + it.size) {
            it.dead = true;
            continue;
        }
        // jcc over a jmp: the inverse jcc to the jmp's target.
        if (it.jcc && i + 1 < items.size()) {
            Item& next = items[i + 1];
            if (!next.align && !next.jcc && !next.dead && next.start == it.start + it.size &&
                m_labels[it.label] == next.start + next.size && !targeted.contains(next.start)) {
                it.cc ^= 1;
                it.label = next.label;
                next.dead = true;
            }
        }
    }
    // A label at the start of padding stays before it; one bound after empty padding goes after the new padding.
    std::vector<u32> keys(items.size());
    for (usize i = 0; i < items.size(); ++i)
        keys[i] = items[i].start + items[i].size;
    std::vector<i32> deltas(items.size());
    auto map = [&](u32 x) {
        usize n = usize(std::upper_bound(keys.begin(), keys.end(), x) - keys.begin());
        return n ? u32(i64(x) - deltas[n - 1]) : x;
    };
    for (bool changed = true; changed;) {
        changed = false;
        i64 delta = 0;
        for (usize i = 0; i < items.size(); ++i) {
            Item& it = items[i];
            it.newStart = u32(i64(it.start) - delta);
            it.newSize = it.align ? (it.align - it.newStart % it.align) % it.align
                         : it.dead        ? 0
                         : it.shortForm   ? 2
                                          : it.size;
            delta += i64(it.size) - i64(it.newSize);
            deltas[i] = i32(delta);
        }
        for (Item& it : items) {
            if (it.align || it.dead || !it.shortForm)
                continue;
            i64 rel = i64(map(m_labels[it.label])) - i64(it.newStart + 2);
            if (!FitsI8(rel)) {
                it.shortForm = false;
                changed = true;
            }
        }
    }
    std::vector<u8> code;
    code.reserve(m_code.size());
    u32 from = 0;
    static constexpr u8 Nops[9][9] = {
        {0x90},
        {0x66, 0x90},
        {0x0f, 0x1f, 0x00},
        {0x0f, 0x1f, 0x40, 0x00},
        {0x0f, 0x1f, 0x44, 0x00, 0x00},
        {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
        {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00},
        {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
        {0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
    };
    for (const Item& it : items) {
        code.insert(code.end(), m_code.begin() + from, m_code.begin() + it.start);
        from = it.start + it.size;
        if (it.align) {
            for (u32 pad = it.newSize; pad;) {
                u32 n = std::min<u32>(pad, 9);
                code.insert(code.end(), Nops[n - 1], Nops[n - 1] + n);
                pad -= n;
            }
            continue;
        }
        if (it.dead)
            continue;
        i64 target = map(m_labels[it.label]);
        bool jcc = it.jcc;
        u8 cc = it.cc;
        if (it.shortForm) {
            code.push_back(jcc ? u8(0x70 | cc) : 0xeb);
            code.push_back(u8(i8(target - i64(it.newStart + 2))));
        } else {
            if (jcc)
                code.push_back(0x0f);
            code.push_back(jcc ? u8(0x80 | cc) : 0xe9);
            i32 rel = i32(target - i64(it.newStart + it.size));
            for (int k = 0; k < 4; ++k)
                code.push_back(u8(u32(rel) >> (8 * k)));
        }
    }
    code.insert(code.end(), m_code.begin() + from, m_code.end());
    m_shrinks.clear();
    for (usize i = 0; i < items.size(); ++i)
        m_shrinks.push_back({items[i].align ? items[i].start + 1 : keys[i], deltas[i]});
    for (u32& l : m_labels)
        if (l != ~0u)
            l = map(l);
    m_code = std::move(code);
    for (const Fixup& f : m_fixups)
        if (f.kind == 0) {
            u32 at = map(f.at);
            i32 rel = i32(m_labels[f.label]) - i32(at + 4);
            std::memcpy(m_code.data() + at, &rel, 4);
        }
    m_fixups.clear();
    m_aligns.clear();
}

u32 Assembler::Moved(u32 offset) const {
    auto it = std::upper_bound(m_shrinks.begin(), m_shrinks.end(), offset,
                               [](u32 x, const Shrink& s) { return x < s.key; });
    return it == m_shrinks.begin() ? offset : u32(i64(offset) - std::prev(it)->delta);
}

void Assembler::Bytes32(u32 v) {
    for (int i = 0; i < 4; ++i)
        Byte(u8(v >> (8 * i)));
}

void Assembler::Bytes64(u64 v) {
    for (int i = 0; i < 8; ++i)
        Byte(u8(v >> (8 * i)));
}

void Assembler::Rex(bool w, u8 reg, u8 index, u8 base, bool force) {
    u8 rex = u8(0x40 | (w ? 8 : 0) | Ext(reg) << 2 | Ext(index) << 1 | Ext(base));
    if (rex != 0x40 || force)
        Byte(rex);
}

void Assembler::RexMem(bool w, u8 reg, const Mem& m, bool force) {
    u8 index = m.index == Gpr::None ? 0 : R(m.index);
    u8 base = m.base == Gpr::None ? 0 : R(m.base);
    Rex(w, reg, index, base, force);
}

void Assembler::ModRmReg(u8 reg, u8 rm) { Byte(u8(0xc0 | Low(reg) << 3 | Low(rm))); }

void Assembler::ModRmMem(u8 reg, const Mem& m) {
    reg = Low(reg);
    if (m.rip) {
        Byte(u8(reg << 3 | 5));
        Bytes32(u32(m.disp));
        return;
    }
    if (m.base == Gpr::None) {
        // Absolute disp32 through a SIB with no base.
        if (m.index == Gpr::None) {
            Byte(u8(reg << 3 | 4));
            Byte(0x25);
        } else {
            Byte(u8(reg << 3 | 4));
            Byte(u8(ScaleBits(m.scale) << 6 | Low(R(m.index)) << 3 | 5));
        }
        Bytes32(u32(m.disp));
        return;
    }
    u8 base = Low(R(m.base));
    u8 mod = m.disp == 0 && base != 5 ? 0 : FitsI8(m.disp) ? 1 : 2;
    if (m.index != Gpr::None || base == 4) {
        Byte(u8(mod << 6 | reg << 3 | 4));
        u8 index = m.index == Gpr::None ? 4 : Low(R(m.index));
        Byte(u8(ScaleBits(m.scale) << 6 | index << 3 | base));
    } else {
        Byte(u8(mod << 6 | reg << 3 | base));
    }
    if (mod == 1)
        Byte(u8(i8(m.disp)));
    else if (mod == 2)
        Bytes32(u32(m.disp));
}

void Assembler::OpRM(bool w, std::initializer_list<u8> opcode, u8 reg, const Mem& m, bool byteReg) {
    RexMem(w, reg, m, byteReg && reg >= 4 && reg < 8);
    for (u8 b : opcode)
        Byte(b);
    ModRmMem(reg, m);
}

void Assembler::OpRR(bool w, std::initializer_list<u8> opcode, u8 reg, u8 rm, bool byteRegs) {
    bool force = byteRegs && ((reg >= 4 && reg < 8) || (rm >= 4 && rm < 8));
    Rex(w, reg, 0, rm, force);
    for (u8 b : opcode)
        Byte(b);
    ModRmReg(reg, rm);
}

void Assembler::MovRR(bool w64, Gpr dst, Gpr src) {
    if (dst == src && w64)
        return;
    OpRR(w64, {0x8b}, R(dst), R(src));
}

void Assembler::MovRIKeepFlags(Gpr dst, i64 imm) {
    if (imm == 0) {
        u8 d = R(dst);
        Rex(false, 0, 0, d);
        Byte(u8(0xb8 | Low(d)));
        Bytes32(0);
        return;
    }
    MovRI(dst, imm);
}

u32 Assembler::MovRI64(Gpr dst, i64 imm) {
    u8 d = R(dst);
    Rex(true, 0, 0, d);
    Byte(u8(0xb8 | Low(d)));
    u32 at = u32(m_code.size());
    Bytes32(u32(u64(imm)));
    Bytes32(u32(u64(imm) >> 32));
    return at;
}

void Assembler::MovRI(Gpr dst, i64 imm) {
    u8 d = R(dst);
    if (imm == 0) {
        OpRR(false, {0x33}, d, d);
    } else if (imm > 0 && imm <= 0xffffffffll) {
        Rex(false, 0, 0, d);
        Byte(u8(0xb8 | Low(d)));
        Bytes32(u32(imm));
    } else if (imm >= INT32_MIN && imm < 0) {
        Rex(true, 0, 0, d);
        Byte(0xc7);
        ModRmReg(0, d);
        Bytes32(u32(i32(imm)));
    } else {
        Rex(true, 0, 0, d);
        Byte(u8(0xb8 | Low(d)));
        Bytes64(u64(imm));
    }
}

void Assembler::Load(u8 size, bool signExtend, Gpr dst, Mem m, bool wide) {
    u8 d = R(dst);
    switch (size) {
    case 1:
        OpRM(signExtend && wide, {0x0f, u8(signExtend ? 0xbe : 0xb6)}, d, m);
        break;
    case 2:
        OpRM(signExtend && wide, {0x0f, u8(signExtend ? 0xbf : 0xb7)}, d, m);
        break;
    case 4:
        if (signExtend)
            OpRM(true, {0x63}, d, m);
        else
            OpRM(false, {0x8b}, d, m);
        break;
    default:
        OpRM(true, {0x8b}, d, m);
        break;
    }
}

void Assembler::Store(u8 size, Mem m, Gpr src) {
    u8 s = R(src);
    switch (size) {
    case 1:
        OpRM(false, {0x88}, s, m, true);
        break;
    case 2:
        Byte(0x66);
        OpRM(false, {0x89}, s, m);
        break;
    case 4:
        OpRM(false, {0x89}, s, m);
        break;
    default:
        OpRM(true, {0x89}, s, m);
        break;
    }
}

void Assembler::StoreImm(u8 size, Mem m, i32 imm) {
    switch (size) {
    case 1:
        OpRM(false, {0xc6}, 0, m);
        Byte(u8(imm));
        break;
    case 2:
        Byte(0x66);
        OpRM(false, {0xc7}, 0, m);
        Byte(u8(imm));
        Byte(u8(imm >> 8));
        break;
    case 4:
        OpRM(false, {0xc7}, 0, m);
        Bytes32(u32(imm));
        break;
    default:
        OpRM(true, {0xc7}, 0, m);
        Bytes32(u32(imm));
        break;
    }
}

void Assembler::Lea(Gpr dst, Mem m) { OpRM(true, {0x8d}, R(dst), m); }
void Assembler::Lea32(Gpr dst, Mem m) { OpRM(false, {0x8d}, R(dst), m); }

void Assembler::MovZx(u8 fromSize, Gpr dst, Gpr src) {
    OpRR(false, {0x0f, u8(fromSize == 1 ? 0xb6 : 0xb7)}, R(dst), R(src), fromSize == 1);
}

void Assembler::MovSx(u8 fromSize, bool w64, Gpr dst, Gpr src) {
    OpRR(w64, {0x0f, u8(fromSize == 1 ? 0xbe : 0xbf)}, R(dst), R(src), fromSize == 1);
}

void Assembler::Movsxd(Gpr dst, Gpr src) { OpRR(true, {0x63}, R(dst), R(src)); }

void Assembler::AluRR(Alu op, bool w64, Gpr dst, Gpr src) { OpRR(w64, {u8(u8(op) << 3 | 3)}, R(dst), R(src)); }

void Assembler::AluRI(Alu op, bool w64, Gpr dst, i32 imm) {
    u8 d = R(dst);
    Rex(w64, 0, 0, d);
    if (FitsI8(imm)) {
        Byte(0x83);
        ModRmReg(u8(op), d);
        Byte(u8(i8(imm)));
    } else if (d == 0) {
        Byte(u8(u8(op) << 3 | 5));
        Bytes32(u32(imm));
    } else {
        Byte(0x81);
        ModRmReg(u8(op), d);
        Bytes32(u32(imm));
    }
}

void Assembler::AluRM(Alu op, bool w64, Gpr dst, Mem m) { OpRM(w64, {u8(u8(op) << 3 | 3)}, R(dst), m); }

void Assembler::AluMR(Alu op, bool w64, Mem m, Gpr src) { OpRM(w64, {u8(u8(op) << 3 | 1)}, R(src), m); }

void Assembler::AluMI(Alu op, u8 size, Mem m, i32 imm) {
    if (size == 1) {
        OpRM(false, {0x80}, u8(op), m);
        Byte(u8(imm));
        return;
    }
    if (size == 2)
        Byte(0x66);
    bool small = FitsI8(imm);
    OpRM(size == 8, {u8(small ? 0x83 : 0x81)}, u8(op), m);
    if (small)
        Byte(u8(i8(imm)));
    else if (size == 2) {
        Byte(u8(imm));
        Byte(u8(imm >> 8));
    } else
        Bytes32(u32(imm));
}

void Assembler::TestRR(bool w64, Gpr a, Gpr b) { OpRR(w64, {0x85}, R(b), R(a)); }

void Assembler::TestRI(bool w64, Gpr a, i32 imm) {
    u8 r = R(a);
    // A mask of the low seven bits sets the same flags on the low byte.
    if (imm >= 0 && imm < 128) {
        Rex(false, 0, 0, r, r >= 4 && r < 8);
        if (r == 0) {
            Byte(0xa8);
        } else {
            Byte(0xf6);
            ModRmReg(0, r);
        }
        Byte(u8(imm));
        return;
    }
    Rex(w64, 0, 0, r);
    if (r == 0) {
        Byte(0xa9);
    } else {
        Byte(0xf7);
        ModRmReg(0, r);
    }
    Bytes32(u32(imm));
}

void Assembler::TestMI8(Mem m, u8 imm) {
    OpRM(false, {0xf6}, 0, m);
    Byte(imm);
}

void Assembler::ImulRR(bool w64, Gpr dst, Gpr src) { OpRR(w64, {0x0f, 0xaf}, R(dst), R(src)); }
void Assembler::ImulRM(bool w64, Gpr dst, Mem m) { OpRM(w64, {0x0f, 0xaf}, R(dst), m); }

void Assembler::ImulRRI(bool w64, Gpr dst, Gpr src, i32 imm) {
    if (FitsI8(imm)) {
        OpRR(w64, {0x6b}, R(dst), R(src));
        Byte(u8(i8(imm)));
    } else {
        OpRR(w64, {0x69}, R(dst), R(src));
        Bytes32(u32(imm));
    }
}

void Assembler::Idiv(bool w64, Gpr src) { OpRR(w64, {0xf7}, 7, R(src)); }
void Assembler::Div(bool w64, Gpr src) { OpRR(w64, {0xf7}, 6, R(src)); }
void Assembler::Mul1(bool w64, Gpr src) { OpRR(w64, {0xf7}, 4, R(src)); }
void Assembler::Imul1(bool w64, Gpr src) { OpRR(w64, {0xf7}, 5, R(src)); }
void Assembler::Popcnt(bool w64, Gpr dst, Gpr src) {
    Byte(0xf3);
    OpRR(w64, {0x0f, 0xb8}, R(dst), R(src));
}
void Assembler::Lzcnt(bool w64, Gpr dst, Gpr src) {
    Byte(0xf3);
    OpRR(w64, {0x0f, 0xbd}, R(dst), R(src));
}
void Assembler::Tzcnt(bool w64, Gpr dst, Gpr src) {
    Byte(0xf3);
    OpRR(w64, {0x0f, 0xbc}, R(dst), R(src));
}
void Assembler::Bsr(bool w64, Gpr dst, Gpr src) { OpRR(w64, {0x0f, 0xbd}, R(dst), R(src)); }
void Assembler::Bsf(bool w64, Gpr dst, Gpr src) { OpRR(w64, {0x0f, 0xbc}, R(dst), R(src)); }
void Assembler::Bswap(bool w64, Gpr r) {
    u8 x = R(r);
    Rex(w64, 0, 0, x);
    Byte(0x0f);
    Byte(u8(0xc8 | (x & 7)));
}
void Assembler::SignExtendAx(bool w64) {
    if (w64)
        Byte(0x48);
    Byte(0x99);
}
void Assembler::Neg(bool w64, Gpr r) { OpRR(w64, {0xf7}, 3, R(r)); }
void Assembler::Not(bool w64, Gpr r) { OpRR(w64, {0xf7}, 2, R(r)); }
void Assembler::ShiftCl(Shift op, bool w64, Gpr r) { OpRR(w64, {0xd3}, u8(op), R(r)); }

void Assembler::ShiftI(Shift op, bool w64, Gpr r, u8 imm) {
    if (imm == 1) {
        OpRR(w64, {0xd1}, u8(op), R(r));
    } else {
        OpRR(w64, {0xc1}, u8(op), R(r));
        Byte(imm);
    }
}

void Assembler::ShiftX(Shift op, bool w64, Gpr dst, Gpr src, Gpr count) {
    u8 pp = op == Shift::Shl ? 1 : op == Shift::Sar ? 2 : 3;
    VexRR(pp, 2, w64, false, 0xf7, R(dst), R(count), R(src));
}

void Assembler::Setcc(Cc c, Gpr r) { OpRR(false, {0x0f, u8(0x90 | u8(c))}, 0, R(r), true); }
void Assembler::Cmov(Cc c, bool w64, Gpr dst, Gpr src) { OpRR(w64, {0x0f, u8(0x40 | u8(c))}, R(dst), R(src)); }
void Assembler::Xchg(bool w64, Gpr a, Gpr b) { OpRR(w64, {0x87}, R(a), R(b)); }

void Assembler::LockCmpxchg(bool w64, Mem m, Gpr src) {
    Byte(0xf0);
    OpRM(w64, {0x0f, 0xb1}, R(src), m);
}

// lock or [rsp], 0: a full barrier, cheaper than mfence.
void Assembler::Fence() {
    Byte(0xf0);
    AluMI(Alu::Or, 4, At(Gpr::Rsp), 0);
}

void Assembler::Jmp(Label l) {
    Byte(0xe9);
    m_fixups.push_back({Offset(), l.id, 1});
    Bytes32(0);
}

void Assembler::CallL(Label l) {
    Byte(0xe8);
    m_fixups.push_back({Offset(), l.id});
    Bytes32(0);
}

void Assembler::Jcc(Cc c, Label l) {
    Byte(0x0f);
    Byte(u8(0x80 | u8(c)));
    m_fixups.push_back({Offset(), l.id, 2});
    Bytes32(0);
}

void Assembler::JmpR(Gpr r) { OpRR(false, {0xff}, 4, R(r)); }
void Assembler::Align(u32 bytes) {
    static constexpr u8 Nops[9][9] = {
        {0x90},
        {0x66, 0x90},
        {0x0f, 0x1f, 0x00},
        {0x0f, 0x1f, 0x40, 0x00},
        {0x0f, 0x1f, 0x44, 0x00, 0x00},
        {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
        {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00},
        {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
        {0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
    };
    usize pad = (bytes - m_code.size() % bytes) % bytes;
    m_aligns.push_back({Offset(), bytes});
    while (pad) {
        usize n = std::min<usize>(pad, 9);
        m_code.insert(m_code.end(), Nops[n - 1], Nops[n - 1] + n);
        pad -= n;
    }
}

void Assembler::CallR(Gpr r) { OpRR(false, {0xff}, 2, R(r)); }

u32 Assembler::CallRip() {
    Byte(0xff);
    Byte(0x15);
    u32 at = Offset();
    for (int i = 0; i < 4; ++i)
        Byte(0);
    return at;
}

void Assembler::Call(const void* target) {
    MovRI(Gpr::R11, i64(reinterpret_cast<uintptr_t>(target)));
    CallR(Gpr::R11);
}

void Assembler::Ret() { Byte(0xc3); }

void Assembler::Push(Gpr r) {
    Rex(false, 0, 0, R(r));
    Byte(u8(0x50 | Low(R(r))));
}

void Assembler::Pop(Gpr r) {
    Rex(false, 0, 0, R(r));
    Byte(u8(0x58 | Low(R(r))));
}

void Assembler::Int3() { Byte(0xcc); }
void Assembler::Ud2() {
    Byte(0x0f);
    Byte(0x0b);
}

void Assembler::SseRR(u8 prefix, u8 op, u8 reg, u8 rm, bool w) {
    if (prefix)
        Byte(prefix);
    Rex(w, reg, 0, rm);
    Byte(0x0f);
    Byte(op);
    ModRmReg(reg, rm);
}

void Assembler::SseRM(u8 prefix, u8 op, u8 reg, const Mem& m, bool w) {
    if (prefix)
        Byte(prefix);
    RexMem(w, reg, m);
    Byte(0x0f);
    Byte(op);
    ModRmMem(reg, m);
}

void Assembler::MovX(bool dbl, Xmm dst, Xmm src) {
    if (dst != src)
        SseRR(0, 0x28, R(dst), R(src)); // movaps copies either width
    (void)dbl;
}

void Assembler::LoadX(bool dbl, Xmm dst, Mem m) { SseRM(dbl ? 0xf2 : 0xf3, 0x10, R(dst), m); }
void Assembler::StoreX(bool dbl, Mem m, Xmm src) { SseRM(dbl ? 0xf2 : 0xf3, 0x11, R(src), m); }
void Assembler::SseOp(Sse op, bool dbl, Xmm dst, Xmm src) { SseRR(dbl ? 0xf2 : 0xf3, u8(op), R(dst), R(src)); }
void Assembler::Ucomi(bool dbl, Xmm a, Xmm b) { SseRR(dbl ? 0x66 : 0, 0x2e, R(a), R(b)); }
void Assembler::CvtSi2F(bool dbl, bool w64, Xmm dst, Gpr src) { SseRR(dbl ? 0xf2 : 0xf3, 0x2a, R(dst), R(src), w64); }
void Assembler::CvttF2Si(bool dbl, bool w64, Gpr dst, Xmm src) { SseRR(dbl ? 0xf2 : 0xf3, 0x2c, R(dst), R(src), w64); }
void Assembler::CvtF2F(bool toDbl, Xmm dst, Xmm src) { SseRR(toDbl ? 0xf3 : 0xf2, 0x5a, R(dst), R(src)); }
void Assembler::MovdToX(bool w64, Xmm dst, Gpr src) { SseRR(0x66, 0x6e, R(dst), R(src), w64); }
void Assembler::MovdFromX(bool w64, Gpr dst, Xmm src) { SseRR(0x66, 0x7e, R(src), R(dst), w64); }
void Assembler::Xorps(Xmm dst, Xmm src) { SseRR(0, 0x57, R(dst), R(src)); }
void Assembler::Orps(Xmm dst, Xmm src) { SseRR(0, 0x56, R(dst), R(src)); }
void Assembler::Andps(Xmm dst, Xmm src) { SseRR(0, 0x54, R(dst), R(src)); }

void Assembler::Round(bool dbl, Xmm dst, Xmm src, u8 mode) {
    u8 d = R(dst), s = R(src);
    Byte(0x66);
    Rex(false, d, 0, s);
    Byte(0x0f);
    Byte(0x3a);
    Byte(dbl ? 0x0b : 0x0a);
    ModRmReg(d, s);
    Byte(u8(mode | 8));
}

void Assembler::Fmadd231(bool dbl, Xmm dst, Xmm a, Xmm b) {
    u8 d = R(dst), v = R(a), m = R(b);
    Byte(0xc4);
    Byte(u8((d & 8 ? 0 : 0x80) | 0x40 | (m & 8 ? 0 : 0x20) | 0x02));
    Byte(u8((dbl ? 0x80 : 0) | (~v & 15) << 3 | 0x01));
    Byte(0xb9);
    ModRmReg(d, m);
}

void Assembler::Fmadd231M(bool dbl, Xmm dst, Xmm a, Mem b) {
    u8 d = R(dst), v = R(a);
    u8 base = b.base == Gpr::None ? 0 : R(b.base), index = b.index == Gpr::None ? 0 : R(b.index);
    Byte(0xc4);
    Byte(u8((d & 8 ? 0 : 0x80) | (index & 8 ? 0 : 0x40) | (base & 8 ? 0 : 0x20) | 0x02));
    Byte(u8((dbl ? 0x80 : 0) | (~v & 15) << 3 | 0x01));
    Byte(0xb9);
    ModRmMem(d, b);
}
void Assembler::MovupsLoad(Xmm dst, Mem m) { SseRM(0, 0x10, R(dst), m); }

void Assembler::VexRR(u8 pp, u8 map, bool w, bool l, u8 op, u8 reg, u8 vvvv, u8 rm) {
    if (map == 1 && !w && !(rm & 8)) {
        Byte(0xc5);
        Byte(u8((reg & 8 ? 0 : 0x80) | (~vvvv & 15) << 3 | (l ? 4 : 0) | pp));
    } else {
        Byte(0xc4);
        Byte(u8((reg & 8 ? 0 : 0x80) | 0x40 | (rm & 8 ? 0 : 0x20) | map));
        Byte(u8((w ? 0x80 : 0) | (~vvvv & 15) << 3 | (l ? 4 : 0) | pp));
    }
    Byte(op);
    ModRmReg(reg, rm);
}

void Assembler::VexRM(u8 pp, u8 map, bool w, bool l, u8 op, u8 reg, u8 vvvv, const Mem& m) {
    u8 base = m.base == Gpr::None ? 0 : R(m.base), index = m.index == Gpr::None ? 0 : R(m.index);
    if (map == 1 && !w && !(base & 8) && !(index & 8)) {
        Byte(0xc5);
        Byte(u8((reg & 8 ? 0 : 0x80) | (~vvvv & 15) << 3 | (l ? 4 : 0) | pp));
    } else {
        Byte(0xc4);
        Byte(u8((reg & 8 ? 0 : 0x80) | (index & 8 ? 0 : 0x40) | (base & 8 ? 0 : 0x20) | map));
        Byte(u8((w ? 0x80 : 0) | (~vvvv & 15) << 3 | (l ? 4 : 0) | pp));
    }
    Byte(op);
    ModRmMem(reg, m);
}

void Assembler::VOp(u8 pp, u8 map, bool l, u8 op, Xmm dst, Xmm a, Xmm b) { VexRR(pp, map, false, l, op, R(dst), R(a), R(b)); }
void Assembler::VLoadU(Xmm dst, Mem m) { VexRM(2, 1, false, true, 0x6f, R(dst), 0, m); }
void Assembler::VStoreU(Mem m, Xmm src) { VexRM(2, 1, false, true, 0x7f, R(src), 0, m); }
void Assembler::VMov(Xmm dst, Xmm src) {
    if (dst != src)
        VexRR(1, 1, false, true, 0x6f, R(dst), 0, R(src));
}
void Assembler::VShiftI(u8 op, u8 ext, Xmm dst, Xmm src, u8 imm) {
    VexRR(1, 1, false, true, op, ext, R(dst), R(src));
    Byte(imm);
}
void Assembler::VBroadcast(bool q, bool l, Xmm dst, Xmm src) { VexRR(1, 2, false, l, q ? 0x59 : 0x58, R(dst), 0, R(src)); }
void Assembler::VMovToX(bool w64, Xmm dst, Gpr src) { VexRR(1, 1, w64, false, 0x6e, R(dst), 0, R(src)); }
void Assembler::VMovFromX(bool w64, Gpr dst, Xmm src) { VexRR(1, 1, w64, false, 0x7e, R(src), 0, R(dst)); }
void Assembler::VPmovsxdq(Xmm dst, Xmm src) { VexRR(1, 2, false, true, 0x25, R(dst), 0, R(src)); }
void Assembler::VExtractHi(Xmm dst, Xmm src) {
    VexRR(1, 3, false, true, 0x39, R(src), 0, R(dst));
    Byte(1);
}
void Assembler::VInsertHi(Xmm dst, Xmm lo, Xmm hi) {
    VexRR(1, 3, false, true, 0x38, R(dst), R(lo), R(hi));
    Byte(1);
}
void Assembler::VShufd(Xmm dst, Xmm src, u8 imm) {
    VexRR(1, 1, false, false, 0x70, R(dst), 0, R(src));
    Byte(imm);
}
void Assembler::Vzeroupper() {
    Byte(0xc5);
    Byte(0xf8);
    Byte(0x77);
}
void Assembler::MovupsStore(Mem m, Xmm src) { SseRM(0, 0x11, R(src), m); }

} // namespace Rift::R6
