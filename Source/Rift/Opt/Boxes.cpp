#include "Rift/Opt/Boxes.h"

#include "Rift/HIR/Graph.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>

#include <format>

namespace Rift::Opt {

bool FindBox(Universe& u, const JMethod* m, BoxMethod& out) {
    if (!m->IsStatic())
        return false;
    auto& sym = u.Symbols();
    if (sym.Str(m->name) != "valueOf")
        return false;
    struct Known {
        std::string_view owner, desc, field, cache;
        i32 low, high;
        bool dynamicHigh;
    };
    static constexpr Known known[] = {
        {"java/lang/Integer", "(I)Ljava/lang/Integer;", "I", "java/lang/Integer$IntegerCache", -128, 127, true},
        {"java/lang/Long", "(J)Ljava/lang/Long;", "J", "java/lang/Long$LongCache", -128, 127, false},
        {"java/lang/Short", "(S)Ljava/lang/Short;", "S", "java/lang/Short$ShortCache", -128, 127, false},
        {"java/lang/Character", "(C)Ljava/lang/Character;", "C", "java/lang/Character$CharacterCache", 0, 127, false},
    };
    std::string_view owner = sym.Str(m->owner->name), desc = sym.Str(m->desc);
    for (const Known& k : known) {
        if (owner != k.owner || desc != k.desc)
            continue;
        JClass* cache = u.Lookup(k.cache);
        if (!cache)
            return false;
        JField* value = m->owner->DeclaredField(sym.Intern("value"), sym.Intern(k.field));
        std::string arrayDesc = std::format("[L{};", k.owner);
        JField* array = cache->DeclaredField(sym.Intern("cache"), sym.Intern(arrayDesc));
        JField* high = k.dynamicHigh ? cache->DeclaredField(sym.Intern("high"), sym.Intern("I")) : nullptr;
        if (!value || !array || !array->IsStatic() || (k.dynamicHigh && !high))
            return false;
        out = {m->owner, value, cache, array, high, k.low, k.high};
        return true;
    }
    return false;
}

u32 SinkBoxes(HIR::Graph& g) {
    using namespace HIR;
    std::vector<ValueId> boxes;
    for (BlockId b : g.ReversePostOrder())
        g.ForEachValue(b, [&](ValueId v) {
            if (g.V(v).op == Op::Box)
                boxes.push_back(v);
        });
    u32 sunk = 0;
    std::vector<u32> seen(g.BlockCount(), 0);
    u32 stamp = 0;
    for (ValueId box : boxes) {
        BlockId home = g.V(box).block;
        std::vector<ValueId> aliases{box}, escapes, compares;
        for (usize i = 0; i < aliases.size(); ++i)
            g.ForEachUse(aliases[i], [&](ValueId user, u32) {
                switch (g.V(user).op) {
                case Op::NullCheck:
                case Op::Pi:
                    if (std::find(aliases.begin(), aliases.end(), user) == aliases.end())
                        aliases.push_back(user);
                    break;
                case Op::GetField:
                case Op::ClassIs:
                case Op::InstanceOf:
                    break;
                case Op::Compare:
                    compares.push_back(user);
                    break;
                default:
                    if (std::find(escapes.begin(), escapes.end(), user) == escapes.end())
                        escapes.push_back(user);
                }
            });
        if (escapes.empty() || compares.empty() || escapes.size() > 8)
            continue;
        std::vector<BlockId> escapeBlocks, compareBlocks;
        for (ValueId e : escapes)
            escapeBlocks.push_back(g.V(e).block);
        for (ValueId c : compares)
            compareBlocks.push_back(g.V(c).block);
        auto has = [](const std::vector<BlockId>& v, BlockId b) { return std::find(v.begin(), v.end(), b) != v.end(); };
        bool ok = true;
        for (usize i = 0; i < escapes.size() && ok; ++i) {
            BlockId eb = escapeBlocks[i];
            ValueId term = g.Terminator(eb);
            if (eb == home || std::count(escapeBlocks.begin(), escapeBlocks.end(), eb) > 1 ||
                (term != NoIndex && g.V(term).op == Op::TryJump)) {
                ok = false;
                break;
            }
            // No comparison later in the same block.
            for (ValueId v = g.V(escapes[i]).next; v != NoIndex && ok; v = g.V(v).next)
                ok = std::find(compares.begin(), compares.end(), v) == compares.end();
            // Nothing after it, short of the box being made again, escapes again or compares.
            ++stamp;
            std::vector<BlockId> work;
            for (const Edge& e : g.B(eb).succs)
                work.push_back(e.target);
            while (!work.empty() && ok) {
                BlockId b = work.back();
                work.pop_back();
                if (b == home || seen[b] == stamp)
                    continue;
                seen[b] = stamp;
                if (has(escapeBlocks, b) || has(compareBlocks, b)) {
                    ok = false;
                    break;
                }
                for (const Edge& e : g.B(b).succs)
                    work.push_back(e.target);
            }
        }
        if (!ok)
            continue;
        ValueId value = g.Operand(box, 0);
        for (ValueId e : escapes) {
            ValueId copy = g.InsertBefore(e, Op::Box, Type::Ref, std::span<const ValueId>(&value, 1), g.V(box).aux);
            g.V(copy).bci = g.V(box).bci;
            g.StampOf(copy) = g.StampOf(box);
            for (u32 i = 0; i < g.OperandCount(e); ++i)
                if (std::find(aliases.begin(), aliases.end(), g.Operand(e, i)) != aliases.end())
                    g.SetOperand(e, i, copy);
        }
        ++sunk;
    }
    return sunk;
}

} // namespace Rift::Opt
