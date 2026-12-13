#include "Rift/HIR/Printer.h"

#include "Rift/Opt/Intrinsics.h"

#include "Rift/HIR/Graph.h"
#include "Rift/Universe/Universe.h"

#include <bit>
#include <cstdio>

namespace Rift::HIR {

namespace {

class Printer {
public:
    explicit Printer(const Graph& g) : m_g(g), m_symbols(g.GetUniverse().Symbols()) {}

    std::string Run();

private:
    void Append(const char* fmt, auto... args) {
        char buf[512];
        int n = std::snprintf(buf, sizeof(buf), fmt, args...);
        m_out.append(buf, n < 0 ? 0 : std::min<usize>(usize(n), sizeof(buf) - 1));
    }
    void Str(Symbol s) { m_out += m_symbols.Str(s); }
    void Aux(const Value& v);
    void ValueLine(ValueId id);

    const Graph& m_g;
    const SymbolTable& m_symbols;
    std::string m_out;
};

void Printer::Aux(const Value& v) {
    switch (v.op) {
    case Op::Const:
        if (v.type == Type::F32)
            Append(" %g", double(std::bit_cast<f32>(u32(v.aux))));
        else if (v.type == Type::F64)
            Append(" %g", std::bit_cast<f64>(v.aux));
        else if (v.type == Type::I64)
            Append(" %lld", (long long)v.aux);
        else
            Append(" %d", i32(u32(v.aux)));
        break;
    case Op::ConstString:
        m_out += " \"";
        Str(Symbol{u32(v.aux)});
        m_out += '"';
        break;
    case Op::ConstMethodType:
        m_out += ' ';
        Str(Symbol{u32(v.aux)});
        break;
    case Op::Compare:
        Append(" %s%s", CondName(CompareCond(v.aux)), v.aux & CompareUnordered ? ".u" : "");
        break;
    case Op::Intrinsic:
    case Op::IntrinsicGuard:
        m_out += ' ';
        m_out += Opt::IntrinsicName(Opt::Intrinsic(v.aux));
        break;
    case Op::ConstClass:
    case Op::ClassInit:
    case Op::New:
    case Op::NewArray:
    case Op::NewMultiArray:
    case Op::InstanceOf:
    case Op::CheckCast:
        m_out += ' ';
        Str(v.Ptr<JClass>()->name);
        break;
    case Op::GetField:
    case Op::PutField:
    case Op::GetStatic:
    case Op::PutStatic: {
        auto* f = v.Ptr<JField>();
        m_out += ' ';
        Str(f->owner->name);
        m_out += '.';
        Str(f->name);
        break;
    }
    case Op::InvokeStatic:
    case Op::InvokeSpecial:
    case Op::InvokeVirtual:
    case Op::InvokeInterface:
    case Op::InvokeHandle: {
        auto* m = v.Ptr<JMethod>();
        m_out += ' ';
        Str(m->owner->name);
        m_out += '.';
        Str(m->name);
        Str(m->desc);
        if (m->clone)
            m_out += "#" + std::to_string(m->clone);
        break;
    }
    case Op::InvokeDynamic:
        Append(" #%u", u32(v.aux));
        break;
    case Op::Param:
    case Op::Convert:
    case Op::Extend:
    case Op::Narrow:
    default:
        break;
    }
}

void Printer::ValueLine(ValueId id) {
    const Value& v = m_g.V(id);
    m_out += "  ";
    if (v.type != Type::Void)
        Append("v%u: %s = ", id, TypeName(v.type));
    m_out += OpName(v.op);
    Aux(v);
    u32 fixed = v.operandCount;
    const Block& b = m_g.B(v.block);
    if (IsTerminator(v.op) && !b.succs.empty())
        fixed = b.succs[0].argBegin;
    for (u32 i = 0; i < fixed; ++i)
        Append("%s v%u", i ? "," : "", m_g.Operand(id, i));
    if (IsTerminator(v.op)) {
        for (u32 s = 0; s < b.succs.size(); ++s) {
            const Edge& e = b.succs[s];
            Append("%s b%u(", s || fixed ? "," : "", e.target);
            for (u32 i = 0; i < e.argCount; ++i)
                Append("%sv%u", i ? ", " : "", m_g.Operand(id, e.argBegin + i));
            m_out += ')';
        }
    }
    const Stamp& st = m_g.StampOf(id);
    if (v.type == Type::Ref && (st.klass || st.flags)) {
        m_out += "  ; ";
        if (st.klass)
            Str(st.klass->name);
        if (st.IsExact())
            m_out += " exact";
        if (st.IsNonNull())
            m_out += " !null";
        if (st.IsAlwaysNull())
            m_out += " null";
    }
    if (v.bci != NoIndex)
        Append("  @%u", v.bci);
    m_out += '\n';
}

std::string Printer::Run() {
    if (const JMethod* m = m_g.Method()) {
        m_out += "method ";
        Str(m->owner->name);
        m_out += '.';
        Str(m->name);
        Str(m->desc);
        m_out += '\n';
    }
    for (BlockId b = 0; b < m_g.BlockCount(); ++b) {
        const Block& blk = m_g.B(b);
        if (blk.dead)
            continue;
        Append("b%u(", b);
        for (usize i = 0; i < blk.params.size(); ++i)
            Append("%sv%u: %s", i ? ", " : "", blk.params[i], TypeName(m_g.V(blk.params[i]).type));
        m_out += "):";
        if (blk.bci != NoIndex)
            Append("  ; @%u", blk.bci);
        if (!blk.preds.empty()) {
            m_out += "  ; preds";
            for (const PredEdge& p : blk.preds)
                Append(" b%u", p.block);
        }
        m_out += '\n';
        m_g.ForEachValue(b, [&](ValueId v) { ValueLine(v); });
    }
    return std::move(m_out);
}

} // namespace

std::string Print(const Graph& g) { return Printer(g).Run(); }

} // namespace Rift::HIR
