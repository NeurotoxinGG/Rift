#pragma once

#include "Rift/HIR/Graph.h"
#include "Rift/Universe/Universe.h"

#include <compare>
#include <deque>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

namespace Rift::Opt {

struct SpecializeOptions {
    u32 maxPerMethod = 8;   // copies of one method
    u32 maxCopies = 1000;   // copies in all
    u32 maxBytecode = 3000; // bytecode bytes of a method worth copying
    // False for callees whose calls the runtime handles itself (natives, intrinsics, kernels).
    std::function<bool(JMethod*)> allow;
    // True for the methods whose calls may ask for copies; copies may always ask for more. The program's own code
    // makes the calls worth it, where all of the class library would spend the code on paths nothing runs.
    std::function<bool(JMethod*)> root;
};

// What a call tells a copy of its callee about one argument: its exact class, and the exact classes final fields of
// it hold.
struct ArgFacts {
    JClass* exact = nullptr;
    std::vector<std::pair<JField*, JClass*>> fields; // by field
    bool Empty() const { return !exact && fields.empty(); }
    auto operator<=>(const ArgFacts&) const = default;
};

// Calls that pass arguments of exact classes into a method too big to inline, where the method dispatches on them
// or on what their final fields hold, call a copy of the method compiled for those classes instead: its calls on
// them become direct and inlinable, and its own calls pass the classes on to copies further down.
class Specializer {
public:
    Specializer(Universe& u, SpecializeOptions options);
    ~Specializer();

    // Points the direct calls of g that qualify at copies; returns how many.
    u32 Run(HIR::Graph& g);
    // Gives the loads of a copy's graph from its parameters the classes its calls promised; returns how many.
    u32 Apply(HIR::Graph& g) const;
    // The next copy made and not yet handed out, or null.
    JMethod* Next();
    // The exact classes of a copy's parameters (receiver first, null where unknown).
    const std::vector<JClass*>& ParamsOf(const JMethod* copy) const;
    // The method a copy was made from.
    JMethod* Original(const JMethod* m) const;
    u32 Copies() const { return u32(m_copies.size()); }

private:
    struct ParamUse {
        bool self = false;           // its own class decides a dispatch
        std::vector<JField*> fields; // final fields of it whose classes do
    };
    struct Facts {
        std::vector<ParamUse> uses;
        std::vector<JClass*> known; // exact classes the method knows of its parameters on its own
    };
    struct Copy {
        JMethod* original;
        std::vector<ArgFacts> args;
        std::vector<JClass*> params; // the exact classes and what the analysis knows of the other parameters
    };
    const Facts& FactsOf(JMethod* m, u32 depth);
    bool Decides(const HIR::Graph& g, HIR::ValueId start, JMethod* m, u32 depth, const std::vector<u8>& loopBlocks,
                 std::vector<HIR::ValueId>* loads, std::vector<JField*>* fields);
    JClass* FieldClass(const HIR::Graph& g, HIR::ValueId object, JField* f);
    // The final fields a constructor stores its parameters in directly, with the parameter's index.
    const std::vector<std::pair<JField*, u32>>& StoresOf(JMethod* constructor);
    JMethod* CopyFor(JMethod* m, const std::vector<ArgFacts>& args);

    Universe& U;
    SpecializeOptions O;
    std::unordered_map<JMethod*, Facts> m_facts;
    std::unordered_map<JMethod*, std::vector<std::pair<JField*, u32>>> m_stores;
    std::map<std::pair<JMethod*, std::vector<ArgFacts>>, JMethod*> m_index;
    std::unordered_map<JMethod*, u32> m_perMethod;
    std::deque<JMethod> m_copies;
    std::unordered_map<const JMethod*, Copy> m_of;
    usize m_handed = 0;
};

} // namespace Rift::Opt
