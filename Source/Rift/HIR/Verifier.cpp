#include "Rift/HIR/Verifier.h"

#include "Rift/HIR/Graph.h"

#include <cstdio>

namespace Rift::HIR {

namespace {

class Verifier {
public:
    Verifier(const Graph& g, std::vector<std::string>& errors) : m_g(g), m_errors(errors) {}

    bool Run();

private:
    void Fail(BlockId b, ValueId v, const char* msg) {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "b%u v%u: %s", b, v, msg);
        m_errors.emplace_back(buf);
    }
    void CheckValue(BlockId b, ValueId v);

    const Graph& m_g;
    std::vector<std::string>& m_errors;
};

void Verifier::CheckValue(BlockId b, ValueId id) {
    const Value& v = m_g.V(id);
    if (v.block != b)
        Fail(b, id, "value block mismatch");
    if (v.op == Op::Param || v.op == Op::Nop)
        Fail(b, id, "param or nop in instruction list");
    for (u32 i = 0; i < v.operandCount; ++i) {
        ValueId o = m_g.Operand(id, i);
        if (o >= m_g.ValueCount() || m_g.V(o).op == Op::Nop || m_g.V(o).type == Type::Void)
            Fail(b, id, "bad operand");
    }
    auto type = [&](u32 i) { return m_g.V(m_g.Operand(id, i)).type; };
    switch (v.op) {
    case Op::Add:
    case Op::Sub:
    case Op::Mul:
    case Op::Div:
    case Op::Rem:
    case Op::And:
    case Op::Or:
    case Op::Xor:
        if (v.operandCount != 2 || type(0) != v.type || type(1) != v.type)
            Fail(b, id, "binary operand types");
        break;
    case Op::Shl:
    case Op::Shr:
    case Op::UShr:
        if (v.operandCount != 2 || type(0) != v.type || type(1) != Type::I32)
            Fail(b, id, "shift operand types");
        break;
    case Op::Pi:
    case Op::NullCheck:
    case Op::CheckCast:
        if (v.type != Type::Ref || type(0) != Type::Ref)
            Fail(b, id, "ref check types");
        break;
    case Op::Branch:
        if (type(0) != Type::Bool)
            Fail(b, id, "branch condition must be bool");
        break;
    default:
        break;
    }
}

bool Verifier::Run() {
    for (BlockId b = 0; b < m_g.BlockCount(); ++b) {
        const Block& blk = m_g.B(b);
        if (blk.dead)
            continue;
        ValueId term = m_g.Terminator(b);
        if (term == NoIndex) {
            Fail(b, NoIndex, "block has no terminator");
            continue;
        }
        u32 throwing = 0;
        for (ValueId v = blk.first; v != NoIndex; v = m_g.V(v).next) {
            if (IsTerminator(m_g.V(v).op) && v != term)
                Fail(b, v, "terminator in middle of block");
            if (MayThrow(m_g.V(v).op) && v != term)
                ++throwing;
            CheckValue(b, v);
        }
        if (m_g.V(term).op == Op::TryJump && (throwing != 1 || blk.succs.size() != 2))
            Fail(b, term, "TryJump block must hold exactly one throwing op");
        for (u32 s = 0; s < blk.succs.size(); ++s) {
            const Edge& e = blk.succs[s];
            const Block& t = m_g.B(e.target);
            if (e.argCount != t.params.size()) {
                Fail(b, term, "edge argument count mismatch");
                continue;
            }
            for (u32 i = 0; i < e.argCount; ++i)
                if (m_g.V(m_g.Operand(term, e.argBegin + i)).type != m_g.V(t.params[i]).type)
                    Fail(b, term, "edge argument type mismatch");
            bool found = false;
            for (const PredEdge& p : t.preds)
                found |= p.block == b && p.succIndex == s;
            if (!found)
                Fail(b, term, "missing pred edge");
        }
    }
    return m_errors.empty();
}

} // namespace

bool Verify(const Graph& g, std::vector<std::string>& errors) { return Verifier(g, errors).Run(); }

} // namespace Rift::HIR
