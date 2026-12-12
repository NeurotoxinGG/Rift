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

struct MethodCode {
    JMethod* method;
    std::vector<Insn> insns;
    std::vector<u32> operands;
    std::vector<EdgeInfo> edges;
    std::vector<u32> moves;
    std::vector<u32> params;
    std::vector<u8> refSlots;
    std::vector<std::pair<RClass*, JMethod*>> caches;
    std::vector<i32> switchKeys;
    u32 slotCount = 0;
};

class Interpreter {
public:
    explicit Interpreter(Vm& vm) : m_vm(vm) {}

    // Returns the result; on exception t.exception is set and the result is zero.
    u64 Invoke(VmThread& t, JMethod* m, const u64* args, u32 argc);
    MethodCode* Code(VmThread& t, JMethod* m);
    void ForEachFrameRoot(VmThread& t, const std::function<void(Object*&)>& f);

private:
    u64 Execute(VmThread& t, MethodCode& code, const u64* args, u32 argc);
    MethodCode* Compile(VmThread& t, JMethod* m);

    Vm& m_vm;
    std::vector<MethodCode*> m_codes;
    std::vector<u8> m_failed;
};

} // namespace Rift::Runtime
