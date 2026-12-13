#pragma once

#include "Rift/HIR/Opcode.h"
#include "Rift/HIR/Stamp.h"
#include "Rift/HIR/Type.h"
#include "Rift/Support/Arena.h"

#include <initializer_list>
#include <unordered_map>
#include <span>
#include <vector>

namespace Rift {
class Universe;
struct JMethod;
} // namespace Rift

namespace Rift::HIR {

using ValueId = u32;
using BlockId = u32;

struct Value {
    Op op;
    Type type;
    u8 flags;
    u8 reserved;
    BlockId block;
    u32 operandBegin;
    u32 operandCount;
    ValueId prev;
    ValueId next;
    u32 firstUse;
    u32 bci;
    u64 aux;

    template <typename T> T* Ptr() const { return reinterpret_cast<T*>(aux); }
};

struct Operand {
    ValueId value;
    ValueId user;
    u32 prevUse;
    u32 nextUse;
};

struct Edge {
    BlockId target;
    u16 argBegin;
    u16 argCount;
};

struct PredEdge {
    BlockId block;
    u32 succIndex;
};

struct Block {
    ValueId first = NoIndex;
    ValueId last = NoIndex;
    std::vector<ValueId> params;
    std::vector<Edge> succs;
    std::vector<PredEdge> preds;
    u32 bci = NoIndex;
    bool dead = false;
    bool exceptional = false;
    bool versioned = false;   // a loop header loop versioning already split
    bool speculated = false;  // in the copy of a loop that loop versioning specialized
};

struct EdgeSpec {
    BlockId target;
    std::span<const ValueId> args;
};

struct SwitchTable {
    u32 count;
    const i32* keys;
};

class Graph {
public:
    Graph(Universe& universe, JMethod* method) : m_universe(universe), m_method(method) {}

    Universe& GetUniverse() const { return m_universe; }
    JMethod* Method() const { return m_method; }
    Arena& GetArena() { return m_arena; }

    BlockId NewBlock();
    BlockId Entry() const { return 0; }
    u32 BlockCount() const { return u32(m_blocks.size()); }
    Block& B(BlockId b) { return m_blocks[b]; }
    const Block& B(BlockId b) const { return m_blocks[b]; }

    u32 ValueCount() const { return u32(m_values.size()); }
    Value& V(ValueId v) { return m_values[v]; }
    const Value& V(ValueId v) const { return m_values[v]; }
    Stamp& StampOf(ValueId v) { return m_stamps[v]; }
    const Stamp& StampOf(ValueId v) const { return m_stamps[v]; }

    ValueId AddParam(BlockId b, Type t);

    // Calls that came from inlined code run in a chain of inlined frames: each a method at a bytecode index, called
    // from its parent frame, or from the graph's own method at the call's bci when parent is 0. Ids count from 1.
    struct InlineFrame {
        JMethod* method;
        u32 bci;
        u32 parent;
    };
    std::vector<InlineFrame> inlineFrames;
    std::unordered_map<ValueId, u32> inlineOf;
    u32 InlineOf(ValueId v) const {
        auto it = inlineOf.find(v);
        return it == inlineOf.end() ? 0 : it->second;
    }
    u32 AddInlineFrame(JMethod* method, u32 bci, u32 parent) {
        inlineFrames.push_back({method, bci, parent});
        return u32(inlineFrames.size());
    }
    ValueId Append(BlockId b, Op op, Type t, std::span<const ValueId> operands = {}, u64 aux = 0);
    ValueId Append(BlockId b, Op op, Type t, std::initializer_list<ValueId> operands, u64 aux = 0) {
        return Append(b, op, t, std::span<const ValueId>(operands.begin(), operands.size()), aux);
    }
    ValueId InsertBefore(ValueId before, Op op, Type t, std::span<const ValueId> operands = {}, u64 aux = 0);
    ValueId InsertBefore(ValueId before, Op op, Type t, std::initializer_list<ValueId> operands, u64 aux = 0) {
        return InsertBefore(before, op, t, std::span<const ValueId>(operands.begin(), operands.size()), aux);
    }
    ValueId Terminate(BlockId b, Op op, std::span<const ValueId> fixed, std::initializer_list<EdgeSpec> edges,
                      u64 aux = 0);
    ValueId Terminate(BlockId b, Op op, std::span<const ValueId> fixed, std::span<const EdgeSpec> edges, u64 aux = 0);

    ValueId Terminator(BlockId b) const {
        ValueId v = m_blocks[b].last;
        return v != NoIndex && IsTerminator(m_values[v].op) ? v : NoIndex;
    }

    u32 OperandCount(ValueId v) const { return m_values[v].operandCount; }
    ValueId Operand(ValueId v, u32 i) const { return m_operands[m_values[v].operandBegin + i].value; }
    void SetOperand(ValueId v, u32 i, ValueId to);
    std::span<const ValueId> EdgeArgs(BlockId b, u32 succ, std::vector<ValueId>& scratch) const;

    template <typename F> void ForEachUse(ValueId v, F&& f) const {
        for (u32 u = m_values[v].firstUse; u != NoIndex;) {
            u32 next = m_operands[u].nextUse;
            f(m_operands[u].user, u - m_values[m_operands[u].user].operandBegin);
            u = next;
        }
    }
    bool HasUses(ValueId v) const { return m_values[v].firstUse != NoIndex; }
    u32 UseCount(ValueId v) const;

    void ReplaceAllUses(ValueId from, ValueId to);
    // Replaces b's terminator with a Jump along successor 'keep', preserving its arguments.
    void FoldToJump(BlockId b, u32 keep);
    // Rebuilds b's terminator with extra arguments appended to the edge to successor succ.
    void AppendEdgeArgs(BlockId b, u32 succ, std::span<const ValueId> extra);
    // Inserts an empty block on the edge from b to its successor succ and returns it.
    BlockId SplitEdge(BlockId b, u32 succ);
    void RemoveParam(BlockId b, u32 index);
    // A TryJump whose block no longer holds a throwing op becomes a Jump; returns true if it changed.
    bool CollapseTryJump(BlockId b);
    void SwapBranchTargets(BlockId b);
    void RemoveUnreachableBlocks();
    // Appends 'to' onto 'from' when 'from' ends in a Jump whose only predecessor edge targets 'to'.
    bool MergeIntoPredecessor(BlockId from, BlockId to);
    void Remove(ValueId v);
    void Unlink(ValueId v);
    void RemoveBlockEdges(BlockId b);

    template <typename F> void ForEachValue(BlockId b, F&& f) const {
        for (ValueId v = m_blocks[b].first; v != NoIndex;) {
            ValueId next = m_values[v].next;
            f(v);
            v = next;
        }
    }

    ValueId ConstI32(BlockId b, i32 v) { return Append(b, Op::Const, Type::I32, {}, u64(u32(v))); }
    ValueId ConstI64(BlockId b, i64 v) { return Append(b, Op::Const, Type::I64, {}, u64(v)); }
    i64 ConstValue(ValueId v) const { return i64(m_values[v].aux); }

    std::vector<BlockId> ReversePostOrder() const;

private:
    ValueId NewValue(Op op, Type t, BlockId b, std::span<const ValueId> operands, u64 aux);
    void AddUse(u32 operandIndex);
    void RemoveUse(u32 operandIndex);
    void LinkAfter(BlockId b, ValueId v, ValueId after);

    Universe& m_universe;
    JMethod* m_method;
    Arena m_arena{16 * 1024};
    std::vector<Value> m_values;
    std::vector<Stamp> m_stamps;
    std::vector<HIR::Operand> m_operands;
    std::vector<Block> m_blocks;
};

} // namespace Rift::HIR
