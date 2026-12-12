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

void Graph::FoldToJump(BlockId b, u32 keep) {
    ValueId term = Terminator(b);
    std::vector<ValueId> args;
    EdgeArgs(b, keep, args);
    BlockId target = m_blocks[b].succs[keep].target;
    u32 bci = m_values[term].bci;
    Remove(term);
    ValueId j = Terminate(b, Op::Jump, {}, {{target, args}});
    m_values[j].bci = bci;
}

void Graph::AppendEdgeArgs(BlockId b, u32 succ, std::span<const ValueId> extra) {
    ValueId term = Terminator(b);
    Value t = m_values[term];
    std::vector<Edge> succs = m_blocks[b].succs;
    u32 edgeArgs = 0;
    for (const Edge& e : succs)
        edgeArgs += e.argCount;
    std::vector<ValueId> fixed;
    for (u32 i = 0; i + edgeArgs < t.operandCount; ++i)
        fixed.push_back(Operand(term, i));
    std::vector<std::vector<ValueId>> args(succs.size());
    std::vector<ValueId> scratch;
    for (u32 s = 0; s < succs.size(); ++s) {
        auto a = EdgeArgs(b, s, scratch);
        args[s].assign(a.begin(), a.end());
        if (s == succ)
            args[s].insert(args[s].end(), extra.begin(), extra.end());
    }
    Remove(term);
    std::vector<EdgeSpec> edges;
    for (u32 s = 0; s < succs.size(); ++s)
        edges.push_back({succs[s].target, args[s]});
    ValueId nt = Terminate(b, t.op, fixed, edges, t.aux);
    m_values[nt].bci = t.bci;
}

BlockId Graph::SplitEdge(BlockId b, u32 succ) {
    ValueId term = Terminator(b);
    Value t = m_values[term];
    std::vector<Edge> succs = m_blocks[b].succs;
    u32 edgeArgs = 0;
    for (const Edge& e : succs)
        edgeArgs += e.argCount;
    std::vector<ValueId> fixed;
    for (u32 i = 0; i + edgeArgs < t.operandCount; ++i)
        fixed.push_back(Operand(term, i));
    std::vector<std::vector<ValueId>> args(succs.size());
    std::vector<ValueId> scratch;
    for (u32 s = 0; s < succs.size(); ++s) {
        auto a = EdgeArgs(b, s, scratch);
        args[s].assign(a.begin(), a.end());
    }
    BlockId n = NewBlock();
    m_blocks[n].bci = m_blocks[succs[succ].target].bci;
    ValueId j = Terminate(n, Op::Jump, {}, {{succs[succ].target, args[succ]}});
    m_values[j].bci = t.bci;
    args[succ].clear();
    Remove(term);
    std::vector<EdgeSpec> edges;
    for (u32 s = 0; s < succs.size(); ++s)
        edges.push_back({s == succ ? n : succs[s].target, args[s]});
    ValueId nt = Terminate(b, t.op, fixed, edges, t.aux);
    m_values[nt].bci = t.bci;
    return n;
}

void Graph::SwapBranchTargets(BlockId b) {
    ValueId term = Terminator(b);
    std::vector<ValueId> a0, a1;
    EdgeArgs(b, 0, a0);
    EdgeArgs(b, 1, a1);
    BlockId t0 = m_blocks[b].succs[0].target, t1 = m_blocks[b].succs[1].target;
    ValueId cond = Operand(term, 0);
    u32 bci = m_values[term].bci;
    Remove(term);
    ValueId t = Terminate(b, Op::Branch, std::span<const ValueId>(&cond, 1), {{t1, a1}, {t0, a0}});
    m_values[t].bci = bci;
}

bool Graph::CollapseTryJump(BlockId b) {
    ValueId term = Terminator(b);
    if (term == NoIndex || m_values[term].op != Op::TryJump)
        return false;
    for (ValueId v = m_blocks[b].first; v != term; v = m_values[v].next)
        if (MayThrow(m_values[v].op))
            return false;
    FoldToJump(b, 0);
    return true;
}

void Graph::RemoveParam(BlockId b, u32 index) {
    Block& blk = m_blocks[b];
    ValueId param = blk.params[index];
    RIFT_ASSERT(!HasUses(param));
    for (const PredEdge& p : blk.preds) {
        ValueId term = Terminator(p.block);
        Value& tv = m_values[term];
        auto& succs = m_blocks[p.block].succs;
        u32 slot = succs[p.succIndex].argBegin + index;
        for (u32 i = slot; i < tv.operandCount; ++i)
            RemoveUse(tv.operandBegin + i);
        for (u32 i = slot; i + 1 < tv.operandCount; ++i)
            m_operands[tv.operandBegin + i].value = m_operands[tv.operandBegin + i + 1].value;
        --tv.operandCount;
        for (u32 i = slot; i < tv.operandCount; ++i)
            AddUse(tv.operandBegin + i);
        --succs[p.succIndex].argCount;
        for (Edge& e : succs)
            if (e.argBegin > slot)
                --e.argBegin;
    }
    blk.params.erase(blk.params.begin() + index);
    for (u32 i = index; i < blk.params.size(); ++i)
        m_values[blk.params[i]].aux = i;
    m_values[param].op = Op::Nop;
    m_values[param].block = NoIndex;
}

void Graph::RemoveUnreachableBlocks() {
    std::vector<u8> reachable(m_blocks.size(), 0);
    for (BlockId b : ReversePostOrder())
        reachable[b] = 1;
    for (BlockId b = 0; b < m_blocks.size(); ++b) {
        if (reachable[b] || m_blocks[b].dead)
            continue;
        if (ValueId t = Terminator(b); t != NoIndex) {
            RemoveBlockEdges(b);
            Value& tv = m_values[t];
            for (u32 i = 0; i < tv.operandCount; ++i)
                RemoveUse(tv.operandBegin + i);
            tv.operandCount = 0;
        }
    }
    for (BlockId b = 0; b < m_blocks.size(); ++b) {
        if (reachable[b] || m_blocks[b].dead)
            continue;
        for (ValueId v = m_blocks[b].first; v != NoIndex;) {
            ValueId next = m_values[v].next;
            Value& val = m_values[v];
            for (u32 i = 0; i < val.operandCount; ++i)
                RemoveUse(val.operandBegin + i);
            val.operandCount = 0;
            v = next;
        }
    }
    for (BlockId b = 0; b < m_blocks.size(); ++b) {
        if (reachable[b] || m_blocks[b].dead)
            continue;
        Block& blk = m_blocks[b];
        for (ValueId v = blk.first; v != NoIndex;) {
            ValueId next = m_values[v].next;
            m_values[v].op = Op::Nop;
            m_values[v].block = NoIndex;
            m_values[v].firstUse = NoIndex;
            v = next;
        }
        for (ValueId p : blk.params) {
            m_values[p].op = Op::Nop;
            m_values[p].block = NoIndex;
            m_values[p].firstUse = NoIndex;
        }
        blk = Block{};
        blk.dead = true;
    }
}

bool Graph::MergeIntoPredecessor(BlockId from, BlockId to) {
    if (from == to || to == 0)
        return false;
    ValueId jump = Terminator(from);
    Block& tb = m_blocks[to];
    if (jump == NoIndex || m_values[jump].op != Op::Jump || tb.preds.size() != 1 || tb.dead)
        return false;
    if (ValueId tt = Terminator(to); tt != NoIndex && m_values[tt].op == Op::TryJump)
        for (ValueId v = m_blocks[from].first; v != jump; v = m_values[v].next)
            if (MayThrow(m_values[v].op))
                return false;
    std::vector<ValueId> args;
    EdgeArgs(from, 0, args);
    for (u32 i = 0; i < tb.params.size(); ++i) {
        ReplaceAllUses(tb.params[i], args[i]);
        m_values[tb.params[i]].op = Op::Nop;
        m_values[tb.params[i]].block = NoIndex;
    }
    tb.params.clear();
    Remove(jump);
    Block& fb = m_blocks[from];
    for (ValueId v = tb.first; v != NoIndex; v = m_values[v].next)
        m_values[v].block = from;
    if (tb.first != NoIndex) {
        m_values[tb.first].prev = fb.last;
        if (fb.last == NoIndex)
            fb.first = tb.first;
        else
            m_values[fb.last].next = tb.first;
        fb.last = tb.last;
    }
    fb.succs = std::move(tb.succs);
    for (u32 i = 0; i < fb.succs.size(); ++i)
        for (PredEdge& p : m_blocks[fb.succs[i].target].preds)
            if (p.block == to && p.succIndex == i)
                p.block = from;
    if (fb.bci == NoIndex)
        fb.bci = tb.bci;
    fb.exceptional |= tb.exceptional;
    tb = Block{};
    tb.dead = true;
    return true;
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
