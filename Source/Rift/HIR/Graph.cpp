#include "Rift/HIR/Graph.h"

#include "Rift/Support/Assert.h"

namespace Rift::HIR {

BlockId Graph::NewBlock() {
    m_blocks.emplace_back();
    return BlockId(m_blocks.size() - 1);
}

ValueId Graph::NewValue(Op op, Type t, BlockId b, std::span<const ValueId> operands, u64 aux) {
    ValueId id = ValueId(m_values.size());
    Value& v = m_values.emplace_back();
    v.op = op;
    v.type = t;
    v.block = b;
    v.operandBegin = u32(m_operands.size());
    v.operandCount = u32(operands.size());
    v.prev = v.next = NoIndex;
    v.firstUse = NoIndex;
    v.bci = NoIndex;
    v.aux = aux;
    m_stamps.emplace_back();
    for (ValueId o : operands) {
        RIFT_ASSERT(o < id);
        m_operands.push_back({o, id, NoIndex, NoIndex});
        AddUse(u32(m_operands.size() - 1));
    }
    return id;
}

void Graph::AddUse(u32 i) {
    HIR::Operand& op = m_operands[i];
    Value& def = m_values[op.value];
    op.prevUse = NoIndex;
    op.nextUse = def.firstUse;
    if (def.firstUse != NoIndex)
        m_operands[def.firstUse].prevUse = i;
    def.firstUse = i;
}

void Graph::RemoveUse(u32 i) {
    HIR::Operand& op = m_operands[i];
    if (op.prevUse != NoIndex)
        m_operands[op.prevUse].nextUse = op.nextUse;
    else
        m_values[op.value].firstUse = op.nextUse;
    if (op.nextUse != NoIndex)
        m_operands[op.nextUse].prevUse = op.prevUse;
    op.prevUse = op.nextUse = NoIndex;
}

void Graph::SetOperand(ValueId v, u32 i, ValueId to) {
    u32 idx = m_values[v].operandBegin + i;
    if (m_operands[idx].value == to)
        return;
    RemoveUse(idx);
    m_operands[idx].value = to;
    AddUse(idx);
}

u32 Graph::UseCount(ValueId v) const {
    u32 n = 0;
    for (u32 u = m_values[v].firstUse; u != NoIndex; u = m_operands[u].nextUse)
        ++n;
    return n;
}

void Graph::ReplaceAllUses(ValueId from, ValueId to) {
    RIFT_ASSERT(from != to);
    for (u32 u = m_values[from].firstUse; u != NoIndex;) {
        u32 next = m_operands[u].nextUse;
        m_operands[u].value = to;
        m_operands[u].prevUse = NoIndex;
        m_operands[u].nextUse = m_values[to].firstUse;
        if (m_values[to].firstUse != NoIndex)
            m_operands[m_values[to].firstUse].prevUse = u;
        m_values[to].firstUse = u;
        u = next;
    }
    m_values[from].firstUse = NoIndex;
}

void Graph::LinkAfter(BlockId b, ValueId v, ValueId after) {
    Block& blk = m_blocks[b];
    Value& val = m_values[v];
    val.block = b;
    val.prev = after;
    if (after == NoIndex) {
        val.next = blk.first;
        blk.first = v;
    } else {
        val.next = m_values[after].next;
        m_values[after].next = v;
    }
    if (val.next == NoIndex)
        blk.last = v;
    else
        m_values[val.next].prev = v;
}

void Graph::Unlink(ValueId v) {
    Value& val = m_values[v];
    if (val.block == NoIndex || val.op == Op::Param)
        return;
    Block& blk = m_blocks[val.block];
    if (val.prev == NoIndex)
        blk.first = val.next;
    else
        m_values[val.prev].next = val.next;
    if (val.next == NoIndex)
        blk.last = val.prev;
    else
        m_values[val.next].prev = val.prev;
    val.prev = val.next = NoIndex;
}

void Graph::Remove(ValueId v) {
    RIFT_ASSERT(!HasUses(v));
    Value& val = m_values[v];
    if (IsTerminator(val.op))
        RemoveBlockEdges(val.block);
    for (u32 i = 0; i < val.operandCount; ++i)
        RemoveUse(val.operandBegin + i);
    Unlink(v);
    val.op = Op::Nop;
    val.operandCount = 0;
    val.block = NoIndex;
}

void Graph::RemoveBlockEdges(BlockId b) {
    for (const Edge& e : m_blocks[b].succs) {
        auto& preds = m_blocks[e.target].preds;
        for (usize i = 0; i < preds.size(); ++i)
            if (preds[i].block == b) {
                preds.erase(preds.begin() + i);
                --i;
            }
    }
    m_blocks[b].succs.clear();
}

ValueId Graph::AddParam(BlockId b, Type t) {
    ValueId v = NewValue(Op::Param, t, b, {}, m_blocks[b].params.size());
    m_blocks[b].params.push_back(v);
    return v;
}

ValueId Graph::Append(BlockId b, Op op, Type t, std::span<const ValueId> operands, u64 aux) {
    RIFT_ASSERT(Terminator(b) == NoIndex);
    ValueId v = NewValue(op, t, b, operands, aux);
    LinkAfter(b, v, m_blocks[b].last);
    return v;
}

ValueId Graph::InsertBefore(ValueId before, Op op, Type t, std::span<const ValueId> operands, u64 aux) {
    BlockId b = m_values[before].block;
    ValueId v = NewValue(op, t, b, operands, aux);
    LinkAfter(b, v, m_values[before].prev);
    return v;
}

ValueId Graph::Terminate(BlockId b, Op op, std::span<const ValueId> fixed, std::initializer_list<EdgeSpec> edges,
                         u64 aux) {
    return Terminate(b, op, fixed, std::span<const EdgeSpec>(edges.begin(), edges.size()), aux);
}

ValueId Graph::Terminate(BlockId b, Op op, std::span<const ValueId> fixed, std::span<const EdgeSpec> edges, u64 aux) {
    RIFT_ASSERT(IsTerminator(op) && Terminator(b) == NoIndex);
    std::vector<ValueId> operands(fixed.begin(), fixed.end());
    Block& blk = m_blocks[b];
    blk.succs.clear();
    for (const EdgeSpec& e : edges) {
        RIFT_CHECK(operands.size() + e.args.size() < 65536);
        blk.succs.push_back({e.target, u16(operands.size()), u16(e.args.size())});
        operands.insert(operands.end(), e.args.begin(), e.args.end());
    }
    for (u32 i = 0; i < blk.succs.size(); ++i)
        m_blocks[blk.succs[i].target].preds.push_back({b, i});
    ValueId v = NewValue(op, Type::Void, b, operands, aux);
    LinkAfter(b, v, m_blocks[b].last);
    return v;
}

std::span<const ValueId> Graph::EdgeArgs(BlockId b, u32 succ, std::vector<ValueId>& scratch) const {
    const Edge& e = m_blocks[b].succs[succ];
    ValueId term = m_blocks[b].last;
    scratch.resize(e.argCount);
    for (u32 i = 0; i < e.argCount; ++i)
        scratch[i] = Operand(term, e.argBegin + i);
    return scratch;
}

std::vector<BlockId> Graph::ReversePostOrder() const {
    std::vector<BlockId> order;
    std::vector<u8> state(m_blocks.size(), 0);
    std::vector<std::pair<BlockId, u32>> stack;
    stack.push_back({0, 0});
    state[0] = 1;
    while (!stack.empty()) {
        auto& [b, i] = stack.back();
        const auto& succs = m_blocks[b].succs;
        if (i < succs.size()) {
            BlockId s = succs[i++].target;
            if (!state[s]) {
                state[s] = 1;
                stack.push_back({s, 0});
            }
        } else {
            order.push_back(b);
            stack.pop_back();
        }
    }
    return {order.rbegin(), order.rend()};
}

} // namespace Rift::HIR
