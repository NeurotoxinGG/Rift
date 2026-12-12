#include "Rift/Analysis/Dominators.h"

#include <algorithm>

namespace Rift::Analysis {

Dominators::Dominators(const HIR::Graph& g) {
    u32 n = g.BlockCount();
    m_rpo = g.ReversePostOrder();
    m_rpoIndex.assign(n, NoIndex);
    for (u32 i = 0; i < m_rpo.size(); ++i)
        m_rpoIndex[m_rpo[i]] = i;
    m_idom.assign(n, NoIndex);
    m_idom[m_rpo[0]] = m_rpo[0];
    auto intersect = [&](BlockId a, BlockId b) {
        while (a != b) {
            while (m_rpoIndex[a] > m_rpoIndex[b])
                a = m_idom[a];
            while (m_rpoIndex[b] > m_rpoIndex[a])
                b = m_idom[b];
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (usize i = 1; i < m_rpo.size(); ++i) {
            BlockId b = m_rpo[i];
            BlockId idom = NoIndex;
            for (const HIR::PredEdge& p : g.B(b).preds) {
                if (m_rpoIndex[p.block] == NoIndex || m_idom[p.block] == NoIndex)
                    continue;
                idom = idom == NoIndex ? p.block : intersect(p.block, idom);
            }
            if (idom != m_idom[b]) {
                m_idom[b] = idom;
                changed = true;
            }
        }
    }
    m_children.assign(n, {});
    for (usize i = 1; i < m_rpo.size(); ++i)
        m_children[m_idom[m_rpo[i]]].push_back(m_rpo[i]);
    m_pre.assign(n, NoIndex);
    m_post.assign(n, NoIndex);
    u32 pre = 0, post = 0;
    std::vector<std::pair<BlockId, u32>> stack{{m_rpo[0], 0}};
    m_pre[m_rpo[0]] = pre++;
    while (!stack.empty()) {
        auto& [b, i] = stack.back();
        if (i < m_children[b].size()) {
            BlockId c = m_children[b][i++];
            m_pre[c] = pre++;
            stack.push_back({c, 0});
        } else {
            m_post[b] = post++;
            stack.pop_back();
        }
    }
}

LoopInfo::LoopInfo(const HIR::Graph& g, const Dominators& dom) {
    u32 n = g.BlockCount();
    m_loopOf.assign(n, NoIndex);
    std::vector<u32> headerLoop(n, NoIndex);
    for (BlockId b : dom.ReversePostOrder()) {
        for (const HIR::Edge& e : g.B(b).succs) {
            BlockId h = e.target;
            if (!dom.Reachable(h) || dom.RpoIndex(h) > dom.RpoIndex(b))
                continue;
            if (!dom.Dominates(h, b)) {
                m_irreducible = true;
                continue;
            }
            if (headerLoop[h] == NoIndex) {
                headerLoop[h] = u32(m_loops.size());
                m_loops.push_back({h, NoIndex, 0, {}, {}});
            }
            m_loops[headerLoop[h]].latches.push_back(b);
        }
    }
    std::vector<u8> inLoop(n, 0);
    for (u32 li = 0; li < m_loops.size(); ++li) {
        Loop& loop = m_loops[li];
        std::fill(inLoop.begin(), inLoop.end(), u8(0));
        inLoop[loop.header] = 1;
        loop.blocks.push_back(loop.header);
        std::vector<BlockId> work(loop.latches.begin(), loop.latches.end());
        while (!work.empty()) {
            BlockId b = work.back();
            work.pop_back();
            if (inLoop[b])
                continue;
            inLoop[b] = 1;
            loop.blocks.push_back(b);
            for (const HIR::PredEdge& p : g.B(b).preds)
                if (dom.Reachable(p.block))
                    work.push_back(p.block);
        }
    }
    std::vector<u32> order(m_loops.size());
    for (u32 i = 0; i < order.size(); ++i)
        order[i] = i;
    std::sort(order.begin(), order.end(),
              [&](u32 a, u32 b) { return m_loops[a].blocks.size() > m_loops[b].blocks.size(); });
    for (u32 li : order)
        for (BlockId b : m_loops[li].blocks) {
            u32 prev = m_loopOf[b];
            m_loopOf[b] = li;
            if (b == m_loops[li].header && prev != NoIndex)
                m_loops[li].parent = prev;
        }
    for (u32 li : order) {
        u32 d = 1;
        for (u32 p = m_loops[li].parent; p != NoIndex; p = m_loops[p].parent)
            ++d;
        m_loops[li].depth = d;
    }
}

} // namespace Rift::Analysis
