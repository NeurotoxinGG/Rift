#pragma once

#include "Rift/Support/Types.h"

#include <functional>

namespace Rift {
struct JClass;
struct JField;
struct JMethod;
} // namespace Rift

namespace Rift::HIR {
class Graph;
}

namespace Rift::Opt {

struct InlineOptions {
    u32 maxCalleeSize = 60; // live values of the optimized callee
    // Calls that ran at least hotCount times while profiled take callees up to maxHotCalleeSize.
    u32 maxHotCalleeSize = 200;
    i64 hotCount = 2000;
    // Without a profile, calls inside loops count as hot.
    bool loopsAreHot = false;
    u32 maxGrowth = 3000;   // values the caller may grow by in total
    u32 rounds = 8;         // inlining depth
    // With a factor, the growth budget is also bounded by factor times the caller's size, at least minGrowth.
    u32 growthFactor = 0;
    u32 minGrowth = 300;
    // When set, the caller never grows past this many values, over all runs of the inliner.
    u32 sizeLimit = 0;
    // False for callees that must keep their own frame or whose code the runtime replaces.
    std::function<bool(JMethod*)> allow;
    // The method a virtual call on an exact receiver class runs, or nullptr.
    std::function<JMethod*(JClass* receiver, JMethod* resolved)> dispatch;
    // Every loaded concrete class below bound with the method a call of resolved runs on it, or nothing when
    // there are more than limit of them.
    std::function<std::vector<std::pair<JClass*, JMethod*>>(JClass* bound, JMethod* resolved, u32 limit)> receivers;
    u32 maxReceivers = 3;
    // The receiver classes a virtual call at bci in method was seen with, when there is a profile.
    std::function<std::vector<JClass*>(JMethod* method, u32 bci)> profile;
    // A profile that lists classes without saying which are hot (one from a whole-program analysis) splits a call
    // more than two ways only when every target is this small in bytecode bytes: each arm is code paid at every site.
    u32 unrankedWideTarget = ~0u;
    // How often the call at bci in method ran while profiled, or -1 without a profile. Calls that never ran stay
    // calls, and hotter calls are inlined first.
    std::function<i64(JMethod* method, u32 bci)> frequency;
    // Calls without a count take hot callees too: code compiled for a hot loop before the rest of it ever ran.
    bool unknownIsHot = false;
    // Where first-tier code counts the receivers of the virtual call at bci in method, or nullptr.
    std::function<void*(JMethod* method, u32 bci)> receiverProfile;
    // The class of the VarHandle a static final field holds, or nullptr when unknown. Accesses through it call the
    // implementation's static method behind a class test.
    std::function<JClass*(JField* field)> varHandleClass;
    // When set, only calls in blocks it accepts are inlined.
    std::function<bool(u32 block)> sites;
};

struct InlineStats {
    u32 inlined = 0;
    u32 devirtualized = 0;
    u32 guarded = 0;
    u32 profiled = 0;
};

// Replaces calls with known targets outside exception handlers by copies of the callee's optimized graph.
InlineStats Inline(HIR::Graph& g, const InlineOptions& options);

} // namespace Rift::Opt
