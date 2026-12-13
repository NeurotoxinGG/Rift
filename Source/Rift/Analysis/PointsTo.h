#pragma once

#include "Rift/HIR/Graph.h"

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Rift {
class Universe;
struct JClass;
struct JMethod;
struct JField;
} // namespace Rift

namespace Rift::Analysis {

struct ReachableMethod {
    JMethod* method;
    std::unique_ptr<HIR::Graph> graph;
    std::vector<u32> nodeOf;
    std::vector<u32> params;
    u32 ret = NoIndex;
    bool neverRuns = false; // class library code the runtime never runs
};

struct PointsToStats {
    u32 methods = 0;
    u32 withCode = 0;
    u32 natives = 0;
    u32 buildFailures = 0;
    u32 instantiated = 0;
    u32 nodes = 0;
    u64 edges = 0;
    u64 typeEntries = 0;
    u64 propagations = 0;
    u32 saturated = 0;
    u32 classObjects = 0;
    u32 reflectiveRoots = 0;
    u32 dynamicLoads = 0;
    u32 openReflectionSites = 0;
    u32 virtualSites = 0;
    u32 deadSites = 0;
    u32 monomorphic = 0;
    u32 bimorphic = 0;
    u32 polymorphic = 0;
};

struct ApplyStats {
    u32 devirtualized = 0;
    u32 stampsTightened = 0;
};

// Context-insensitive, field-based type-flow analysis over HIR that discovers reachable code.
class PointsTo {
public:
    explicit PointsTo(Universe& u);
    ~PointsTo();

    bool AddMain(JClass* mainClass, std::string& error);
    void AddRuntimeRoots();
    void AddRoot(JMethod* m);
    void Run(const std::function<void(const PointsToStats&)>& progress = {});

    PointsToStats Stats() const;
    std::span<const std::unique_ptr<ReachableMethod>> Methods() const;
    std::span<JClass* const> Instantiated() const;
    std::span<JMethod* const> ReachedNatives() const;
    // The method whose code first reached m, or null for roots and methods reached outside any method's code.
    JMethod* ReachedFrom(JMethod* m) const;
    std::span<const u32> TypesOf(const ReachableMethod& m, HIR::ValueId v) const;
    // The one exact class of the non-null values a field, a method's result or its parameter i (receiver first)
    // can hold, or null when there may be several.
    JClass* ExactField(const JField* f) const;
    JClass* ExactReturn(const JMethod* m) const;
    JClass* ExactParam(const JMethod* m, u32 i) const;
    // Every class the receiver of the virtual call at bci in m can have, or nothing when unknown or more than limit.
    std::vector<JClass*> SiteReceivers(const JMethod* m, u32 bci, u32 limit) const;
    // Rewrites the reachable graphs with the results: direct calls and exact stamps.
    ApplyStats Apply();
    const std::vector<std::string>& Errors() const;

private:
    struct State;
    std::unique_ptr<State> m_s;
};

} // namespace Rift::Analysis
