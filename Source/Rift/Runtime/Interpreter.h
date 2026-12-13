#pragma once

#include "Rift/HIR/Opcode.h"
#include "Rift/HIR/Type.h"
#include "Rift/Runtime/Vm.h"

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
// and target plus the classes it has seen. mega is set once a fifth class shows up.
struct SiteCache {
    RClass* klass = nullptr;
    JMethod* target = nullptr;
    RClass* seen[4] = {};
    u32 hits[4] = {};   // calls per class in seen
    u32 count = 0;
    u8 current = 0;     // the index of klass in seen
    bool mega = false;
};

struct SiteProfile {
    bool known = false; // the method was interpreted, so count is meaningful
    u32 count = 0;
    // Empty when the site saw none or more than four; classes taking a small share of the calls are left out, so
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

struct MethodCode {
    JMethod* method;
    std::vector<OsrPoint> osr;
    std::vector<Insn> insns;
    std::vector<u32> operands;
    std::vector<EdgeInfo> edges;
    std::vector<u32> moves;
    std::vector<u32> params;
    std::vector<u8> refSlots;
    std::vector<SiteCache> caches;
    std::vector<i32> switchKeys;
    u32 slotCount = 0;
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

    Vm& m_vm;
    std::vector<MethodCode*> m_codes;
    std::vector<u8> m_failed;
    std::unique_ptr<Jit> m_jit;
    std::vector<u32> m_hotness; // invocations and back edges; ~0u once compilation was attempted
    u32 m_threshold = ~0u;
};

} // namespace Rift::Runtime
