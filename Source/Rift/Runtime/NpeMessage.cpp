#include "Rift/Runtime/NpeMessage.h"

#include "Rift/ClassFile/ClassFile.h"
#include "Rift/ClassFile/Descriptor.h"
#include "Rift/ClassFile/Opcodes.h"

#include <format>
#include <vector>

namespace Rift::Runtime {

namespace {

constexpr i32 Unknown = -1;
// The second slot of a long or double.
constexpr i32 Upper = -2;
constexpr u32 MaxDetail = 5;

u16 U2(const u8* p) { return u16(p[0] << 8 | p[1]); }
i32 S4(const u8* p) { return i32(u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]); }

// A class or type as HotSpot names it in these messages: dotted, with Object and String unqualified.
std::string ExternalClass(std::string_view internal) {
    std::string s(internal);
    for (char& c : s)
        if (c == '/')
            c = '.';
    if (s == "java.lang.Object" || s == "java.lang.String")
        return s.substr(10);
    return s;
}

std::string ExternalType(std::string_view desc) {
    usize dims = 0;
    while (dims < desc.size() && desc[dims] == '[')
        ++dims;
    std::string_view base = desc.substr(dims);
    std::string out;
    switch (base.empty() ? 'V' : base[0]) {
    case 'Z': out = "boolean"; break;
    case 'B': out = "byte"; break;
    case 'C': out = "char"; break;
    case 'S': out = "short"; break;
    case 'I': out = "int"; break;
    case 'J': out = "long"; break;
    case 'F': out = "float"; break;
    case 'D': out = "double"; break;
    case 'V': out = "void"; break;
    default: out = ExternalClass(base.substr(1, base.size() - 2)); break;
    }
    for (usize i = 0; i < dims; ++i)
        out += "[]";
    return out;
}

struct Analysis {
    SymbolTable& sym;
    const JMethod* m;
    const ConstantPool& pool;
    std::span<const u8> code;
    std::vector<std::optional<std::vector<i32>>> stacks;
    bool failed = false;

    u32 Slots(std::string_view fieldDesc) const { return fieldDesc[0] == 'J' || fieldDesc[0] == 'D' ? 2 : 1; }

    MemberRef Member(u32 pc) const {
        MemberRef r{};
        pool.Member(U2(&code[pc + 1]), r);
        return r;
    }

    std::string_view InvokeDesc(u32 pc) const {
        if (Bc(code[pc]) == Bc::InvokeDynamic) {
            u16 bootstrap;
            Symbol name, desc;
            if (pool.Dynamic(U2(&code[pc + 1]), bootstrap, name, desc))
                return sym.Str(desc);
            return "()V";
        }
        return sym.Str(Member(pc).desc);
    }

    static u32 ArgSlots(std::string_view desc) {
        u32 n = 0;
        MethodDescIterator it(desc);
        TypeDesc t;
        while (it.Next(t))
            n += IsWide(t.type) ? 2 : 1;
        return n;
    }

    void Merge(u32 pc, const std::vector<i32>& stack, std::vector<u32>& work) {
        if (pc >= code.size())
            return;
        auto& at = stacks[pc];
        if (!at) {
            at = stack;
            work.push_back(pc);
            return;
        }
        if (at->size() != stack.size()) {
            failed = true;
            return;
        }
        bool changed = false;
        for (usize i = 0; i < stack.size(); ++i)
            if ((*at)[i] != stack[i] && (*at)[i] != Unknown) {
                (*at)[i] = (*at)[i] == Upper || stack[i] == Upper ? Upper : Unknown;
                changed = true;
            }
        if (changed)
            work.push_back(pc);
    }

    void Run() {
        stacks.assign(code.size(), std::nullopt);
        std::vector<u32> work;
        Merge(0, {}, work);
        for (const ExceptionHandler& h : m->info->code->handlers)
            Merge(h.handlerPc, {Unknown}, work);
        while (!work.empty() && !failed) {
            u32 pc = work.back();
            work.pop_back();
            std::vector<i32> s = *stacks[pc];
            Step(pc, s, work);
        }
    }

    bool Pop(std::vector<i32>& s, u32 n) {
        if (s.size() < n) {
            failed = true;
            return false;
        }
        s.resize(s.size() - n);
        return true;
    }

    void Push(std::vector<i32>& s, i32 source, u32 slots) {
        s.push_back(source);
        if (slots == 2)
            s.push_back(Upper);
    }

    void Step(u32 pc, std::vector<i32>& s, std::vector<u32>& work) {
        u8 op = code[pc];
        u32 len = InstructionLength(code.data(), pc, u32(code.size()));
        if (!len) {
            failed = true;
            return;
        }
        u32 next = pc + len;
        i32 src = i32(pc);
        auto popPush = [&](u32 pop, u32 push) {
            if (Pop(s, pop) && push)
                Push(s, src, push);
        };
        auto branch = [&](i32 offset) { Merge(u32(i32(pc) + offset), s, work); };
        bool falls = true;
        switch (op) {
        case 0x00: break;
        case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
        case 0x0b: case 0x0c: case 0x0d: case 0x10: case 0x11: case 0x12: case 0x13:
            popPush(0, 1);
            break;
        case 0x09: case 0x0a: case 0x0e: case 0x0f: case 0x14:
            popPush(0, 2);
            break;
        case 0x15: case 0x17: case 0x19: popPush(0, 1); break;
        case 0x16: case 0x18: popPush(0, 2); break;
        case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x22: case 0x23: case 0x24: case 0x25:
        case 0x2a: case 0x2b: case 0x2c: case 0x2d:
            popPush(0, 1);
            break;
        case 0x1e: case 0x1f: case 0x20: case 0x21: case 0x26: case 0x27: case 0x28: case 0x29:
            popPush(0, 2);
            break;
        case 0x2e: case 0x30: case 0x32: case 0x33: case 0x34: case 0x35: popPush(2, 1); break;
        case 0x2f: case 0x31: popPush(2, 2); break;
        case 0x36: case 0x38: case 0x3a: popPush(1, 0); break;
        case 0x37: case 0x39: popPush(2, 0); break;
        case 0x3b: case 0x3c: case 0x3d: case 0x3e: case 0x43: case 0x44: case 0x45: case 0x46:
        case 0x4b: case 0x4c: case 0x4d: case 0x4e:
            popPush(1, 0);
            break;
        case 0x3f: case 0x40: case 0x41: case 0x42: case 0x47: case 0x48: case 0x49: case 0x4a:
            popPush(2, 0);
            break;
        case 0x4f: case 0x51: case 0x53: case 0x54: case 0x55: case 0x56: popPush(3, 0); break;
        case 0x50: case 0x52: popPush(4, 0); break;
        case 0x57: popPush(1, 0); break;
        case 0x58: popPush(2, 0); break;
        case 0x59: // dup
            if (!s.empty()) s.push_back(s.back()); else failed = true;
            break;
        case 0x5a: // dup_x1
            if (s.size() >= 2) s.insert(s.end() - 2, s.back()); else failed = true;
            break;
        case 0x5b: // dup_x2
            if (s.size() >= 3) s.insert(s.end() - 3, s.back()); else failed = true;
            break;
        case 0x5c: // dup2
            if (s.size() >= 2) { i32 a = s[s.size() - 2], b = s.back(); s.push_back(a); s.push_back(b); } else failed = true;
            break;
        case 0x5d: // dup2_x1
            if (s.size() >= 3) { i32 a = s[s.size() - 2], b = s.back(); s.insert(s.end() - 3, {a, b}); } else failed = true;
            break;
        case 0x5e: // dup2_x2
            if (s.size() >= 4) { i32 a = s[s.size() - 2], b = s.back(); s.insert(s.end() - 4, {a, b}); } else failed = true;
            break;
        case 0x5f: // swap
            if (s.size() >= 2) std::swap(s[s.size() - 1], s[s.size() - 2]); else failed = true;
            break;
        case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6a: case 0x6c: case 0x6e: case 0x70: case 0x72:
        case 0x78: case 0x7a: case 0x7c: case 0x7e: case 0x80: case 0x82:
            popPush(2, 1);
            break;
        case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6b: case 0x6d: case 0x6f: case 0x71: case 0x73:
        case 0x7f: case 0x81: case 0x83:
            popPush(4, 2);
            break;
        case 0x79: case 0x7b: case 0x7d: popPush(3, 2); break;
        case 0x74: case 0x76: popPush(1, 1); break;
        case 0x75: case 0x77: popPush(2, 2); break;
        case 0x84: break;
        case 0x85: case 0x87: case 0x8c: case 0x8d: popPush(1, 2); break;
        case 0x86: case 0x8b: case 0x91: case 0x92: case 0x93: popPush(1, 1); break;
        case 0x88: case 0x89: case 0x8e: case 0x90: popPush(2, 1); break;
        case 0x8a: case 0x8f: popPush(2, 2); break;
        case 0x94: case 0x97: case 0x98: popPush(4, 1); break;
        case 0x95: case 0x96: popPush(2, 1); break;
        case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0xc6: case 0xc7:
            if (Pop(s, 1))
                branch(i16(U2(&code[pc + 1])));
            break;
        case 0x9f: case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: case 0xa5: case 0xa6:
            if (Pop(s, 2))
                branch(i16(U2(&code[pc + 1])));
            break;
        case 0xa7: branch(i16(U2(&code[pc + 1]))); falls = false; break;
        case 0xc8: branch(S4(&code[pc + 1])); falls = false; break;
        case 0xa8: case 0xc9: case 0xa9: failed = true; break; // jsr and ret are inlined before this runs
        case 0xaa: case 0xab: {
            if (!Pop(s, 1))
                break;
            u32 at = (pc + 4) & ~3u;
            branch(S4(&code[at]));
            if (op == 0xaa) {
                i32 lo = S4(&code[at + 4]), hi = S4(&code[at + 8]);
                for (i32 i = 0; i <= hi - lo; ++i)
                    branch(S4(&code[at + 12 + u32(i) * 4]));
            } else {
                i32 n = S4(&code[at + 4]);
                for (i32 i = 0; i < n; ++i)
                    branch(S4(&code[at + 12 + u32(i) * 8]));
            }
            falls = false;
            break;
        }
        case 0xac: case 0xad: case 0xae: case 0xaf: case 0xb0: case 0xb1: case 0xbf:
            falls = false;
            break;
        case 0xb2: popPush(0, Slots(sym.Str(Member(pc).desc))); break;
        case 0xb3: popPush(Slots(sym.Str(Member(pc).desc)), 0); break;
        case 0xb4: popPush(1, Slots(sym.Str(Member(pc).desc))); break;
        case 0xb5: popPush(1 + Slots(sym.Str(Member(pc).desc)), 0); break;
        case 0xb6: case 0xb7: case 0xb8: case 0xb9: case 0xba: {
            std::string_view desc = InvokeDesc(pc);
            u32 args = ArgSlots(desc) + (op == 0xb8 || op == 0xba ? 0 : 1);
            std::string_view ret = desc.substr(desc.find(')') + 1);
            popPush(args, ret == "V" ? 0 : Slots(ret));
            break;
        }
        case 0xbb: popPush(0, 1); break;
        case 0xbc: case 0xbd: case 0xbe: case 0xc1: popPush(1, 1); break;
        case 0xc0: break; // checkcast passes its value through
        case 0xc2: case 0xc3: popPush(1, 0); break;
        case 0xc4: { // wide
            u8 w = code[pc + 1];
            if (w == 0x84)
                break;
            if (w == 0x15 || w == 0x17 || w == 0x19) popPush(0, 1);
            else if (w == 0x16 || w == 0x18) popPush(0, 2);
            else if (w == 0x36 || w == 0x38 || w == 0x3a) popPush(1, 0);
            else if (w == 0x37 || w == 0x39) popPush(2, 0);
            else failed = true;
            break;
        }
        case 0xc5: popPush(code[pc + 3], 1); break;
        default: failed = true; break;
        }
        if (falls && !failed)
            Merge(next, s, work);
    }

    // A local variable by its name in the local variable table, or as HotSpot names it without one.
    std::string Local(u32 slot, u32 pc) const {
        for (const LocalVariable& v : m->info->code->locals)
            if (v.slot == slot && pc >= v.startPc && pc < u32(v.startPc) + v.length)
                return std::string(sym.Str(v.name));
        if (!m->IsStatic() && slot == 0)
            return "this";
        u32 at = m->IsStatic() ? 0 : 1;
        MethodDescIterator it(sym.Str(m->desc));
        TypeDesc t;
        for (u32 param = 1; it.Next(t); ++param) {
            if (at == slot)
                return std::format("<parameter{}>", param);
            at += IsWide(t.type) ? 2 : 1;
        }
        return std::format("<local{}>", slot);
    }

    std::string MethodName(u32 pc) const {
        MemberRef r = Member(pc);
        std::string out = ExternalClass(sym.Str(r.owner)) + "." + std::string(sym.Str(r.name)) + "(";
        MethodDescIterator it(sym.Str(r.desc));
        TypeDesc t;
        for (bool first = true; it.Next(t); first = false)
            out += (first ? "" : ", ") + ExternalType(t.text);
        return out + ")";
    }

    // The source of the stack slot at depth below the top before pc runs.
    i32 SourceOf(u32 pc, u32 depth) const {
        const auto& s = stacks[pc];
        if (!s || s->size() <= depth)
            return Unknown;
        return (*s)[s->size() - 1 - depth];
    }

    // Describes the value the instruction at pc pushed; false when it cannot.
    bool Describe(i32 source, std::string& out, u32 detail, bool inner) const {
        if (source < 0 || detail == 0)
            return false;
        u32 pc = u32(source);
        u8 op = code[pc];
        switch (op) {
        case 0x01: out += "null"; return true;
        case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
            out += std::to_string(i32(op) - 3);
            return true;
        case 0x10: out += std::to_string(i8(code[pc + 1])); return true;
        case 0x11: out += std::to_string(i16(U2(&code[pc + 1]))); return true;
        case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: out += Local(code[pc + 1], pc); return true;
        case 0x1a: case 0x1b: case 0x1c: case 0x1d: out += Local(op - 0x1a, pc); return true;
        case 0x1e: case 0x1f: case 0x20: case 0x21: out += Local(op - 0x1e, pc); return true;
        case 0x22: case 0x23: case 0x24: case 0x25: out += Local(op - 0x22, pc); return true;
        case 0x26: case 0x27: case 0x28: case 0x29: out += Local(op - 0x26, pc); return true;
        case 0x2a: case 0x2b: case 0x2c: case 0x2d: out += Local(op - 0x2a, pc); return true;
        case 0xc4:
            out += Local(U2(&code[pc + 2]), pc);
            return true;
        case 0xb2: {
            MemberRef r = Member(pc);
            out += ExternalClass(sym.Str(r.owner)) + "." + std::string(sym.Str(r.name));
            return true;
        }
        case 0xb4: {
            std::string object;
            if (Describe(SourceOf(pc, 0), object, detail - 1, true))
                out += object + ".";
            out += sym.Str(Member(pc).name);
            return true;
        }
        case 0x2e: case 0x2f: case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: {
            std::string array, index;
            if (!Describe(SourceOf(pc, 1), array, detail - 1, true))
                return false;
            if (!Describe(SourceOf(pc, 0), index, detail - 1, true))
                index = "...";
            out += array + "[" + index + "]";
            return true;
        }
        case 0xb6: case 0xb7: case 0xb8: case 0xb9:
            if (!inner)
                out += "the return value of ";
            out += "\"" + MethodName(pc) + "\"";
            return true;
        default:
            return false;
        }
    }
};

} // namespace

std::optional<std::string> NpeMessage(SymbolTable& sym, const JMethod* m, u32 bci) {
    if (!m || !m->info || !m->info->code || !m->owner->file)
        return std::nullopt;
    std::span<const u8> code(m->info->code->bytecode.data(), m->info->code->bytecode.size());
    if (bci >= code.size())
        return std::nullopt;
    Analysis a{sym, m, m->owner->file->pool, code};
    std::string action;
    u32 depth = 0;
    u8 op = code[bci];
    switch (op) {
    case 0x2e: action = "Cannot load from int array"; depth = 1; break;
    case 0x2f: action = "Cannot load from long array"; depth = 1; break;
    case 0x30: action = "Cannot load from float array"; depth = 1; break;
    case 0x31: action = "Cannot load from double array"; depth = 1; break;
    case 0x32: action = "Cannot load from object array"; depth = 1; break;
    case 0x33: action = "Cannot load from byte/boolean array"; depth = 1; break;
    case 0x34: action = "Cannot load from char array"; depth = 1; break;
    case 0x35: action = "Cannot load from short array"; depth = 1; break;
    case 0x4f: action = "Cannot store to int array"; depth = 2; break;
    case 0x50: action = "Cannot store to long array"; depth = 3; break;
    case 0x51: action = "Cannot store to float array"; depth = 2; break;
    case 0x52: action = "Cannot store to double array"; depth = 3; break;
    case 0x53: action = "Cannot store to object array"; depth = 2; break;
    case 0x54: action = "Cannot store to byte/boolean array"; depth = 2; break;
    case 0x55: action = "Cannot store to char array"; depth = 2; break;
    case 0x56: action = "Cannot store to short array"; depth = 2; break;
    case 0xbe: action = "Cannot read the array length"; break;
    case 0xbf: action = "Cannot throw exception"; break;
    case 0xc2: action = "Cannot enter synchronized block"; break;
    case 0xc3: action = "Cannot exit synchronized block"; break;
    case 0xb4: action = std::format("Cannot read field \"{}\"", sym.Str(a.Member(bci).name)); break;
    case 0xb5: {
        MemberRef r = a.Member(bci);
        action = std::format("Cannot assign field \"{}\"", sym.Str(r.name));
        depth = a.Slots(sym.Str(r.desc));
        break;
    }
    case 0xb6: case 0xb7: case 0xb9: {
        MemberRef r = a.Member(bci);
        // A constructor call never meets null: the exception was made explicitly.
        if (sym.Str(r.name) == "<init>")
            return std::nullopt;
        action = std::format("Cannot invoke \"{}\"", a.MethodName(bci));
        depth = Analysis::ArgSlots(sym.Str(r.desc));
        break;
    }
    default:
        return std::nullopt;
    }
    a.Run();
    if (a.failed)
        return action;
    i32 source = a.SourceOf(bci, depth);
    std::string cause;
    if (a.Describe(source, cause, MaxDetail, false)) {
        bool invoke = source >= 0 && code[u32(source)] >= 0xb6 && code[u32(source)] <= 0xb9;
        action += invoke ? " because " + cause + " is null" : " because \"" + cause + "\" is null";
    }
    return action;
}

} // namespace Rift::Runtime
