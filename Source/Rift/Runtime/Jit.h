#pragma once

#include "Rift/HIR/GraphBuilder.h"
#include "Rift/Opt/Specialize.h"
#include "Rift/R6/CodeHeap.h"
#include "Rift/Runtime/Image.h"
#include "Rift/Runtime/LinkedImage.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/Vm.h"
#include "Rift/Support/Arena.h"

#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>

namespace Rift::HIR {
class Graph;
}

namespace Rift::Runtime {


struct JitOptions {
    bool enabled = true;
    u32 threshold = 8000;
    u32 limit = ~0u;          // compile at most this many methods
    std::string only;          // compile only methods whose name contains this
    std::string dump;          // print the MIR of methods whose name contains this
    bool trace = false;
    bool inlining = true;
    bool escapeAnalysis = true;
    bool unroll = true;
    bool vectorize = true;
    // Two tiers: hot methods compile first with shallow inlining, and those that keep running (tierUp entries and
    // loop iterations) compile again with full inlining. Off, everything compiles once with full inlining.
    bool tiered = true;
    u32 tierUp = 5000;
    // Loop iterations an interpreted activation runs before it moves into compiled code.
    u32 osr = 100000;
};

// Compiles hot methods from their optimized HIR through MIR and R6 into executable memory.
class Jit {
public:
    explicit Jit(Vm& vm);
    ~Jit();

    const JitOptions& Options() const { return m_options; }
    // Returns the compiled entry of m, or nullptr when it cannot be compiled.
    JitEntry Compile(VmThread& t, JMethod* m);
    // Compiles a first-tier method again with full inlining and installs it.
    void TierUp(VmThread& t, JMethod* m);
    // Second-tier code of m entered at the loop header at bci with the given locals; not installed anywhere.
    JitEntry CompileOsr(VmThread& t, JMethod* m, u32 bci, std::span<const u16> locals,
                        std::span<const HIR::Type> types);

    // Compiled entries by method id. The table never moves, so compiled code reads it directly.
    static constexpr u32 TableSize = 1u << 20;
    JitEntry* Table() const { return m_table; }
    JitEntry Entry(JMethod* m) const { return m->id < TableSize ? m_table[m->id] : nullptr; }
    // Records m's compiled entry, in the table and in the slot compiled callers call through.
    void SetEntry(JMethod* m, JitEntry e);
    // The slot compiled code calls m through: its entry once compiled, before that a stub that runs it through the
    // interpreter, which compiles or installs it in turn. Call sites need neither a test nor a slow path.
    JitEntry* CallSlot(JMethod* m);
    JitEntry* Calls() const { return m_calls; }

    // Ahead-of-time compilation: code with relocations instead of addresses, and installing it in a later run.
    bool CompileForImage(VmThread& t, JMethod* m, ImageMethod& out, std::string& err);
    // A specialized copy goes into cell rather than its method's entry.
    bool Install(VmThread& t, const ImageMethod& im, std::string& err, JitEntry* cell = nullptr);
    bool InstallLinked(VmThread& t, u32 index, std::string& err, JitEntry* cell = nullptr);
    bool CheckFact(std::string_view key, u64 value, std::string_view method, std::string& err);
    // Keeps an image whose methods are installed when first called. bytes holds what the methods' code views point
    // into, unless that outlives the VM already.
    void AddImage(Image image, std::vector<u8> bytes = {});
    // The entry of m from the image, installing it on the first call; nullptr when the image lacks it.
    JitEntry FromImage(VmThread& t, JMethod* m);
    // Code linked into the executable: runs in place, reading addresses from table.
    void AddLinked(LinkedImage image, const u8* text, u64* table);
    u32 Compiled() const { return m_compiled; }
    // Ahead of time: calls with arguments of exact classes may go to copies of their callees made for them.
    void EnableSpecialization(u32 maxCopies, std::function<bool(JMethod*)> root = {});
    // The next such copy to compile, or null.
    JMethod* NextCopy() { return m_specializer ? m_specializer->Next() : nullptr; }

private:
    Vm& m_vm;
    JitOptions m_options;
    struct ReceiverSet {
        usize loaded;
        std::vector<std::pair<JClass*, JMethod*>> list;
    };
    std::map<std::pair<JClass*, JMethod*>, ReceiverSet> m_receivers;
    std::vector<std::pair<JClass*, JMethod*>> Receivers(JClass* bound, JMethod* resolved, u32 limit);
    std::unique_ptr<HIR::Graph> Optimized(JMethod* m, std::string& err, bool aot = false, bool quick = false,
                                          const HIR::BuildOptions* build = nullptr);
    JitEntry CompileTier(VmThread& t, JMethod* m, bool quick, const HIR::BuildOptions* osr = nullptr);
    u32* m_counters = nullptr; // first-tier entry and loop counts, by method id
    std::vector<u8> m_tier;    // 1 or 2 once compiled, by method id
    JMethod* FindMethod(std::string_view key);
    JField* FindField(std::string_view key);
    bool Resolve(VmThread& t, std::string_view sym, FrameInfo* frame, u64& out, std::string& err);
    R6::CodeHeap m_heap;
    JitEntry* m_table = nullptr;
    JitEntry* m_calls = nullptr;
    u8* m_stubAt = nullptr;
    u8* m_stubEnd = nullptr;
    void* m_stubCommon = nullptr;
    u32 m_compiled = 0;
    usize m_codeBytes = 0;
    Image m_image;
    std::vector<u8> m_imageBytes;
    // The image's methods in key order, found by binary search.
    std::vector<u32> m_imageIndex;
    Arena m_linkedFrames{usize(64) << 10}; // frame infos of installed image methods
    std::string_view ImageKey(u32 i);
    void SortImageIndex(u32 count);
    i64 FindImageMethod(std::string_view key);
    std::vector<u8> m_imageTried; // by method id
    bool m_imageTrace = false;
    LinkedImage m_linked;
    const u8* m_linkedText = nullptr;
    u64* m_linkedTable = nullptr;
    std::vector<u8> m_slotFilled;
    FILE* m_record = nullptr; // RIFT_RECORD: methods run without image code, for a later build's --methods
    std::unique_ptr<Opt::Specializer> m_specializer;
    // Image code of specialized copies by key: each calls through its own cell, filled when first resolved.
    std::unordered_map<std::string, JitEntry*> m_copyCells;
    std::deque<JitEntry> m_copyCellStore;
    bool InstallCopy(VmThread& t, std::string_view key, JitEntry* cell, std::string& err);
};

} // namespace Rift::Runtime
