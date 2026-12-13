#pragma once

#include "Rift/HIR/Opcode.h"
#include "Rift/HIR/Type.h"
#include "Rift/Runtime/Vm.h"

#include <cstdlib>

namespace Rift::Runtime {

struct Insn {
    HIR::Op op;
    HIR::Type type;
    HIR::Type sub;
    u8 pad;
    u32 dst;
    u32 a;
    u32 b;
    u32 c;
    u32 handler;
    u32 bci;
    u64 aux;
};

struct EdgeInfo {
    u32 target;
    u32 moveBegin;
    u32 moveCount;
};

// A call site's profile, which the JIT inlines by: how often it ran and, for virtual calls, the last receiver class
// and target plus the classes it has seen. mega is set once one more than SiteClasses shows up.
constexpr u32 SiteClasses = 8;
struct SiteCache {
    RClass* klass = nullptr;
    JMethod* target = nullptr;
    RClass* seen[SiteClasses] = {};
    u32 hits[SiteClasses] = {}; // calls per class in seen
    u32 count = 0;
    u8 current = 0;     // the index of klass in seen
    bool mega = false;
};

struct SiteProfile {
    bool known = false; // the method was interpreted, so count is meaningful
    u32 count = 0;
    // Empty when the site saw none or more than SiteClasses; classes taking a small share of the calls are left out, so
    // what ran only once during startup does not crowd a hot site.
    std::vector<RClass*> classes;
};

using JitEntry = u64 (*)(VmThread* thread, u64 a0, u64 a1, u64 a2, const u64* rest);

// A loop header where a long-running interpreted activation moves into compiled code.
struct OsrPoint {
    u32 bci;
    u32 count = 0;
    bool failed = false;
    JitEntry entry = nullptr;
    std::vector<u16> locals;
    std::vector<HIR::Type> types;
};

// What stack walks read from a frame: its method, which of its slots hold references, and the bytecode index of
// each pc. Compiled methods keep no slots; a linked executable holds these as plain data.
struct FrameInfo {
    JMethod* method = nullptr;
    u32 slotCount = 0;
    u32 siteCount = 0;
    const u8* refSlots = nullptr;
    const u16* siteBcis = nullptr;
    // Compiled code: the site of each call by its return address offset, ascending, so a frame needs no pc store
    // at its calls. A site of ExplicitSite means the frame's pc names it.
    const u8* code = nullptr;
    u32 codeSize = 0;
    u32 callCount = 0;
    const u32* callReturns = nullptr;
    const u16* callSites = nullptr;
    static constexpr u32 ExplicitSite = 0xfffe;
    // Sites inside inlined code: the innermost inlined frame of each, by ascending site. A frame runs its method at a
    // bci and is called from its parent, or from this frame's own method at the site's bci when parent is 0.
    struct InlinedFrame {
        JMethod* method;
        u32 bci;
        u32 parent; // id counting from 1
    };
    const InlinedFrame* inlined = nullptr;
    u32 inlinedSiteCount = 0;
    const u32* inlinedSites = nullptr;
    const u32* inlinedFrameOf = nullptr;
};

struct MethodCode : FrameInfo {
    std::vector<OsrPoint> osr;
    std::vector<Insn> insns;
    std::vector<u32> operands;
    std::vector<EdgeInfo> edges;
    std::vector<u32> moves;
    std::vector<u32> params;
    std::vector<u8> refSlotStore;
    std::vector<SiteCache> caches;
    std::vector<i32> switchKeys;
    std::vector<u16> bcis;
    std::vector<u32> returnStore;
    std::vector<u16> siteStore;
    std::vector<InlinedFrame> inlinedStore;
    std::vector<u32> inlinedSiteStore, inlinedFrameStore;
    void SetCalls(const u8* start, usize size, std::span<const std::pair<u32, u32>> calls) {
        code = start;
        codeSize = u32(size);
        returnStore.clear();
        siteStore.clear();
        for (auto [ret, site] : calls) {
            returnStore.push_back(ret);
            siteStore.push_back(u16(std::min<u32>(site, ExplicitSite)));
        }
        callCount = u32(returnStore.size());
        callReturns = returnStore.data();
        callSites = siteStore.data();
    }
    // Points the frame info at the vectors, once they are complete.
    void Publish() {
        bcis.resize(insns.size());
        for (usize i = 0; i < insns.size(); ++i)
            bcis[i] = u16(insns[i].bci);
        siteCount = u32(bcis.size());
        siteBcis = bcis.data();
        refSlots = refSlotStore.data();
        inlined = inlinedStore.data();
        inlinedSiteCount = u32(inlinedSiteStore.size());
        inlinedSites = inlinedSiteStore.data();
        inlinedFrameOf = inlinedFrameStore.data();
    }
};

class Jit;
// Compiled code takes its first RegisterArgs argument slots in registers and the rest through a pointer.
constexpr u32 RegisterArgs = 3;

class Interpreter {
public:
    explicit Interpreter(Vm& vm);
    ~Interpreter();

    // Returns the result; on exception t.exception is set and the result is zero.
    u64 Invoke(VmThread& t, JMethod* m, const u64* args, u32 argc);
    MethodCode* Code(VmThread& t, JMethod* m);
    // The receiver classes the virtual call at bci in m has seen while interpreted; empty when it saw none or more
    // than four.
    SiteProfile Profile(JMethod* m, u32 bci) const;
    // The cache of the virtual or interface call at bci in m, or nullptr when m was never interpreted.
    SiteCache* VirtualSite(JMethod* m, u32 bci);
    Jit& GetJit() { return *m_jit; }
    usize CodeBytes() const;
    usize CodeCount() const;
    void ForEachFrameRoot(VmThread& t, const std::function<void(Object*&)>& f);

private:
    u64 Execute(VmThread& t, MethodCode& code, const u64* args, u32 argc);
    MethodCode* Compile(VmThread& t, JMethod* m);

    JitEntry Tier(VmThread& t, JMethod* m);
public:
    // A closed world runs only code compiled ahead of time: no interpreter, no JIT.
    void SetClosedWorld() {
        m_closedWorld = !std::getenv("RIFT_ALLOW_INTERP");
        m_threshold = ~0u;
    }
private:
    bool m_closedWorld = false;

    Vm& m_vm;
    std::vector<MethodCode*> m_codes;
    std::vector<u8> m_failed;
    std::unique_ptr<Jit> m_jit;
    std::vector<u32> m_hotness; // invocations and back edges; ~0u once compilation was attempted
    u32 m_threshold = ~0u;
};

} // namespace Rift::Runtime
