#include "Rift/ClassFile/JsrInliner.h"

#include "Rift/ClassFile/Opcodes.h"
#include "Rift/Support/Arena.h"
#include "Rift/Support/BitVector.h"

#include <cstring>
#include <map>
#include <vector>

namespace Rift {

namespace {

constexpr u32 MaxCodeLength = 65535;

i16 S2(const u8* p) { return i16(u16(p[0] << 8 | p[1])); }
i32 S4(const u8* p) { return i32(u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]); }

bool IsCondBranch(Bc op) { return (op >= Bc::IfEq && op <= Bc::IfACmpNe) || op == Bc::IfNull || op == Bc::IfNonNull; }

Bc InvertBranch(Bc op) {
    if (op == Bc::IfNull)
        return Bc::IfNonNull;
    if (op == Bc::IfNonNull)
        return Bc::IfNull;
    u8 k = u8(op) - u8(Bc::IfEq);
    return Bc(u8(Bc::IfEq) + (k ^ 1));
}

struct Instance {
    u32 subroutine;
    u32 parent;
    u32 returnPc;
    std::vector<u32> newPc;
    u32 begin = 0;
    u32 end = 0;
};

struct Fixup {
    u32 at;
    u32 base;
    u32 instance;
    u32 pc;
};

class Inliner {
public:
    Inliner(const Code& code, Arena& arena, std::string& error)
        : m_code(code), m_bc(code.bytecode.data()), m_len(u32(code.bytecode.size())), m_arena(arena), m_error(error) {}

    const Code* Run();

private:
    bool Fail(std::string msg) {
        m_error = std::move(msg);
        return false;
    }
    bool Flood(u32 sub, u32 entry);
    bool Emit(u32 instance);
    u32 Resolve(u32 instance, u32 pc);
    u32 Spawn(u32 parent, u32 sub, u32 returnPc);
    void Put1(u8 v) { m_out.push_back(v); }
    void Put4(i32 v) {
        for (int s = 24; s >= 0; s -= 8)
            m_out.push_back(u8(u32(v) >> s));
    }
    void Jump(u32 instance, u32 pc) {
        Put1(u8(Bc::GotoW));
        m_fixups.push_back({u32(m_out.size()), u32(m_out.size() - 1), instance, pc});
        Put4(0);
    }

    const Code& m_code;
    const u8* m_bc;
    u32 m_len;
    Arena& m_arena;
    std::string& m_error;
    std::vector<BitVector> m_owned;
    std::map<u32, u32> m_subroutineOf;
    std::vector<Instance> m_instances;
    std::vector<u8> m_out;
    std::vector<Fixup> m_fixups;
};

bool Inliner::Flood(u32 sub, u32 entry) {
    std::vector<u32> work{entry};
    for (bool changed = true; changed;) {
        changed = false;
        while (!work.empty()) {
            u32 pc = work.back();
            work.pop_back();
            if (pc >= m_len)
                return Fail("control flow falls off code");
            if (m_owned[sub].TestAndSet(pc))
                continue;
            changed = true;
            u32 n = InstructionLength(m_bc, pc, m_len);
            if (!n)
                return Fail("malformed bytecode");
            Bc op = Bc(m_bc[pc]);
            auto target = [&](i32 off) { work.push_back(u32(i32(pc) + off)); };
            switch (op) {
            case Bc::Jsr:
            case Bc::JsrW: {
                u32 t = u32(i32(pc) + (op == Bc::Jsr ? S2(m_bc + pc + 1) : S4(m_bc + pc + 1)));
                if (!m_subroutineOf.count(t)) {
                    u32 id = u32(m_owned.size());
                    m_subroutineOf[t] = id;
                    m_owned.emplace_back(m_len);
                }
                work.push_back(pc + n);
                break;
            }
            case Bc::Ret:
            case Bc::IReturn:
            case Bc::LReturn:
            case Bc::FReturn:
            case Bc::DReturn:
            case Bc::AReturn:
            case Bc::Return:
            case Bc::AThrow:
                break;
            case Bc::Wide:
                if (m_bc[pc + 1] != u8(Bc::Ret))
                    work.push_back(pc + n);
                break;
            case Bc::Goto:
                target(S2(m_bc + pc + 1));
                break;
            case Bc::GotoW:
                target(S4(m_bc + pc + 1));
                break;
            case Bc::TableSwitch:
            case Bc::LookupSwitch: {
                u32 base = (pc + 4) & ~3u;
                target(S4(m_bc + base));
                if (op == Bc::TableSwitch) {
                    i32 lo = S4(m_bc + base + 4), hi = S4(m_bc + base + 8);
                    for (i64 k = 0; k <= i64(hi) - lo; ++k)
                        target(S4(m_bc + base + 12 + u32(k) * 4));
                } else {
                    u32 count = u32(S4(m_bc + base + 4));
                    for (u32 k = 0; k < count; ++k)
                        target(S4(m_bc + base + 12 + k * 8));
                }
                break;
            }
            default:
                if (IsCondBranch(op))
                    target(S2(m_bc + pc + 1));
                work.push_back(pc + n);
                break;
            }
        }
        for (const ExceptionHandler& h : m_code.handlers) {
            if (m_owned[sub].Get(h.handlerPc))
                continue;
            for (u32 pc = h.startPc; pc < h.endPc; ++pc)
                if (m_owned[sub].Get(pc)) {
                    work.push_back(h.handlerPc);
                    break;
                }
        }
    }
    return true;
}

u32 Inliner::Spawn(u32 parent, u32 sub, u32 returnPc) {
    for (u32 i = parent; i != NoIndex; i = m_instances[i].parent)
        if (m_instances[i].subroutine == sub)
            return NoIndex;
    Instance inst;
    inst.subroutine = sub;
    inst.parent = parent;
    inst.returnPc = returnPc;
    inst.newPc.assign(m_len, NoIndex);
    m_instances.push_back(std::move(inst));
    return u32(m_instances.size() - 1);
}

u32 Inliner::Resolve(u32 instance, u32 pc) {
    for (u32 i = instance; i != NoIndex; i = m_instances[i].parent)
        if (m_owned[m_instances[i].subroutine].Get(pc))
            return m_instances[i].newPc[pc];
    return NoIndex;
}

bool Inliner::Emit(u32 index) {
    u32 sub = m_instances[index].subroutine;
    m_instances[index].begin = u32(m_out.size());
    u32 expectNext = NoIndex;
    for (u32 pc = 0; pc < m_len;) {
        u32 n = InstructionLength(m_bc, pc, m_len);
        if (!m_owned[sub].Get(pc)) {
            pc += n;
            continue;
        }
        if (expectNext != NoIndex && expectNext != pc)
            Jump(index, expectNext);
        expectNext = NoIndex;
        m_instances[index].newPc[pc] = u32(m_out.size());
        Bc op = Bc(m_bc[pc]);
        const u8* p = m_bc + pc;
        bool fallsThrough = true;
        switch (op) {
        case Bc::Jsr:
        case Bc::JsrW: {
            u32 t = u32(i32(pc) + (op == Bc::Jsr ? S2(p + 1) : S4(p + 1)));
            u32 child = Spawn(index, m_subroutineOf[t], pc + n);
            if (child == NoIndex)
                return Fail("recursive subroutine");
            Put1(u8(Bc::AConstNull));
            Jump(child, t);
            fallsThrough = false;
            break;
        }
        case Bc::Ret:
        case Bc::Wide:
            if (op == Bc::Wide && p[1] != u8(Bc::Ret)) {
                m_out.insert(m_out.end(), p, p + n);
                break;
            }
            if (m_instances[index].parent == NoIndex)
                return Fail("ret outside of subroutine");
            Jump(m_instances[index].parent, m_instances[index].returnPc);
            fallsThrough = false;
            break;
        case Bc::Goto:
        case Bc::GotoW:
            Jump(index, u32(i32(pc) + (op == Bc::Goto ? S2(p + 1) : S4(p + 1))));
            fallsThrough = false;
            break;
        case Bc::TableSwitch:
        case Bc::LookupSwitch: {
            u32 start = u32(m_out.size());
            Put1(u8(op));
            while (m_out.size() % 4)
                Put1(0);
            u32 base = (pc + 4) & ~3u;
            auto offset = [&](i32 off) {
                m_fixups.push_back({u32(m_out.size()), start, index, u32(i32(pc) + off)});
                Put4(0);
            };
            offset(S4(m_bc + base));
            if (op == Bc::TableSwitch) {
                i32 lo = S4(m_bc + base + 4), hi = S4(m_bc + base + 8);
                Put4(lo);
                Put4(hi);
                for (i64 k = 0; k <= i64(hi) - lo; ++k)
                    offset(S4(m_bc + base + 12 + u32(k) * 4));
            } else {
                u32 count = u32(S4(m_bc + base + 4));
                Put4(i32(count));
                for (u32 k = 0; k < count; ++k) {
                    Put4(S4(m_bc + base + 8 + k * 8));
                    offset(S4(m_bc + base + 12 + k * 8));
                }
            }
            fallsThrough = false;
            break;
        }
        case Bc::IReturn:
        case Bc::LReturn:
        case Bc::FReturn:
        case Bc::DReturn:
        case Bc::AReturn:
        case Bc::Return:
        case Bc::AThrow:
            m_out.insert(m_out.end(), p, p + n);
            fallsThrough = false;
            break;
        default:
            if (IsCondBranch(op)) {
                Put1(u8(InvertBranch(op)));
                Put1(0);
                Put1(8);
                Jump(index, u32(i32(pc) + S2(p + 1)));
            } else {
                m_out.insert(m_out.end(), p, p + n);
            }
            break;
        }
        if (fallsThrough)
            expectNext = pc + n;
        pc += n;
        if (m_out.size() > MaxCodeLength)
            return Fail("inlined subroutines exceed maximum code length");
    }
    if (expectNext != NoIndex)
        Jump(index, expectNext);
    m_instances[index].end = u32(m_out.size());
    return true;
}

const Code* Inliner::Run() {
    m_owned.emplace_back(m_len);
    if (!Flood(0, 0))
        return nullptr;
    for (u32 s = 1; s < m_owned.size(); ++s) {
        u32 entry = 0;
        for (auto [pc, id] : m_subroutineOf)
            if (id == s)
                entry = pc;
        if (!Flood(s, entry))
            return nullptr;
    }
    Spawn(NoIndex, 0, NoIndex);
    for (u32 i = 0; i < m_instances.size(); ++i)
        if (!Emit(i))
            return nullptr;
    for (const Fixup& f : m_fixups) {
        u32 target = Resolve(f.instance, f.pc);
        if (target == NoIndex) {
            Fail("branch to code outside any subroutine instance");
            return nullptr;
        }
        i32 off = i32(target) - i32(f.base);
        for (int k = 0; k < 4; ++k)
            m_out[f.at + k] = u8(u32(off) >> (24 - 8 * k));
    }
    std::vector<ExceptionHandler> handlers;
    for (const ExceptionHandler& h : m_code.handlers) {
        for (u32 i = 0; i < m_instances.size(); ++i) {
            const Instance& inst = m_instances[i];
            u32 first = NoIndex, lastEnd = NoIndex;
            for (u32 pc = h.startPc; pc < h.endPc; ++pc) {
                if (inst.newPc[pc] == NoIndex)
                    continue;
                if (first == NoIndex)
                    first = inst.newPc[pc];
                u32 n = InstructionLength(m_bc, pc, m_len);
                u32 next = NoIndex;
                for (u32 q = pc + n; q < m_len && next == NoIndex; q += InstructionLength(m_bc, q, m_len))
                    if (inst.newPc[q] != NoIndex)
                        next = inst.newPc[q];
                lastEnd = next != NoIndex && next > inst.newPc[pc] ? next : inst.end;
            }
            if (first == NoIndex)
                continue;
            u32 target = Resolve(i, h.handlerPc);
            if (target == NoIndex || lastEnd > 65535) {
                Fail("unmappable exception handler");
                return nullptr;
            }
            handlers.push_back({u16(first), u16(lastEnd), u16(target), h.catchType});
        }
    }
    std::vector<LineNumber> lines;
    for (const LineNumber& ln : m_code.lines)
        for (const Instance& inst : m_instances)
            if (ln.pc < m_len && inst.newPc[ln.pc] != NoIndex)
                lines.push_back({u16(inst.newPc[ln.pc]), ln.line});

    auto* code = m_arena.New<Code>(m_code);
    u8* bytes = static_cast<u8*>(m_arena.Allocate(m_out.size(), 1));
    std::memcpy(bytes, m_out.data(), m_out.size());
    code->bytecode = {bytes, m_out.size()};
    auto* hs = m_arena.NewArray<ExceptionHandler>(handlers.size());
    std::copy(handlers.begin(), handlers.end(), hs);
    code->handlers = {hs, handlers.size()};
    auto* ls = m_arena.NewArray<LineNumber>(lines.size());
    std::copy(lines.begin(), lines.end(), ls);
    code->lines = {ls, lines.size()};
    // Old code with subroutines; its local variable names are not worth remapping.
    code->locals = {};
    return code;
}

} // namespace

bool HasSubroutines(const Code& code) {
    const u8* bc = code.bytecode.data();
    u32 len = u32(code.bytecode.size());
    for (u32 pc = 0; pc < len;) {
        u8 op = bc[pc];
        if (op == u8(Bc::Jsr) || op == u8(Bc::JsrW) || op == u8(Bc::Ret) ||
            (op == u8(Bc::Wide) && pc + 1 < len && bc[pc + 1] == u8(Bc::Ret)))
            return true;
        u32 n = InstructionLength(bc, pc, len);
        if (!n)
            return false;
        pc += n;
    }
    return false;
}

const Code* InlineSubroutines(const Code& code, Arena& arena, std::string& error) {
    Inliner inliner(code, arena, error);
    return inliner.Run();
}

} // namespace Rift
