#pragma once

#include "Rift/HIR/Graph.h"

#include <vector>

namespace Rift::Analysis {

using HIR::BlockId;

class Dominators {
public:
    explicit Dominators(const HIR::Graph& g);

    BlockId Idom(BlockId b) const { return m_idom[b]; }
    bool Reachable(BlockId b) const { return m_rpoIndex[b] != NoIndex; }
    bool Dominates(BlockId a, BlockId b) const {
        return Reachable(a) && Reachable(b) && m_pre[a] <= m_pre[b] && m_post[b] <= m_post[a];
    }
    const std::vector<BlockId>& Children(BlockId b) const { return m_children[b]; }
    const std::vector<BlockId>& ReversePostOrder() const { return m_rpo; }
    u32 RpoIndex(BlockId b) const { return m_rpoIndex[b]; }

private:
    std::vector<BlockId> m_rpo;
    std::vector<u32> m_rpoIndex;
    std::vector<BlockId> m_idom;
    std::vector<std::vector<BlockId>> m_children;
    std::vector<u32> m_pre;
    std::vector<u32> m_post;
};

struct Loop {
    BlockId header;
    u32 parent;
    u32 depth;
    std::vector<BlockId> blocks;
    std::vector<BlockId> latches;
};

class LoopInfo {
public:
    LoopInfo(const HIR::Graph& g, const Dominators& dom);

    u32 LoopOf(BlockId b) const { return m_loopOf[b]; }
    u32 Depth(BlockId b) const { return m_loopOf[b] == NoIndex ? 0 : m_loops[m_loopOf[b]].depth; }
    const std::vector<Loop>& Loops() const { return m_loops; }
    bool IsHeader(BlockId b) const { return m_loopOf[b] != NoIndex && m_loops[m_loopOf[b]].header == b; }
    bool HasIrreducible() const { return m_irreducible; }

private:
    std::vector<Loop> m_loops;
    std::vector<u32> m_loopOf;
    bool m_irreducible = false;
};

} // namespace Rift::Analysis
