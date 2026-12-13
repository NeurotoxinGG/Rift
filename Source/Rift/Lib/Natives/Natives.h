#pragma once

#include "Rift/HIR/Opcode.h"
#include "Rift/Runtime/Vm.h"

#include <string>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Runtime {

using NativeFn = u64 (*)(VmThread& t, const u64* args);

// Implementations of native methods and Rift substitutions of Java methods.
class Natives {
public:
    explicit Natives(Vm& vm);
    ~Natives();

    void Register(std::string_view owner, std::string_view name, std::string_view desc, NativeFn fn);
    NativeFn Find(JMethod* m);
    // Leaves run from compiled code without the VM lock: they neither block nor touch shared VM structures, and
    // throw only through Throw, which takes the lock.
    void Leaf(NativeFn fn) { m_leaves.insert(fn); }
    bool IsLeaf(NativeFn fn) const { return m_leaves.contains(fn); }

    // Natives without a Rift implementation: JNI libraries loaded by the program.
    u64 CallUnbound(VmThread& t, JMethod* m, const u64* args, u32 argc);
    u64 InvokeHandle(VmThread& t, JMethod* m, Symbol callDesc, const u64* args, u32 argc);
    // Methods of classes the class library spins at run time that Rift runs itself, such as bound method handle
    // species: false when m is not one.
    static bool CallSpun(VmThread& t, JMethod* m, const u64* args, u32 argc, u64& result);
    u64 ResolveConstant(VmThread& t, JMethod* m, HIR::Op op, u64 aux);
    Object* NewMultiArray(VmThread& t, RClass* c, std::span<const i32> dims);

    bool LoadNativeLibrary(VmThread& t, const std::string& path);
    void* LibraryHandle(const std::string& path);
    void OnInitialized(VmThread& t, RClass* c);
    void OnMirrorCreated(VmThread& t, RClass* c, Object* mirror);
    void PrintBacktrace(VmThread& t, Object* throwable);
    bool IsDaemon(Vm& vm, Object* javaThread);
    // Records the interpreter stack into a throwable's backtrace.
    void FillInStackTrace(VmThread& t, Object* throwable);
    void ForEachRoot(const std::function<void(Object*&)>& f);
    void ProcessWeak(const std::function<Object*(Object*)>& forward);
    std::vector<Object*>& GlobalRefs() { return m_globalRefs; }
    // Strong handles for native peers that keep Java objects across calls: a stable slot each, freed when the peer
    // is disposed, and a GC root until then. Slot 0 is never handed out.
    u32 NewHandle(Object* o);
    Object* Handle(u32 h) const { return m_handleChunks[h >> HandleChunkBits][h & (HandleChunk - 1)]; }
    void FreeHandle(u32 h);

    // Module membership of classes, as the class library defines modules.
    void DefineModule(VmThread& t, Object* module, Array* packages);
    void SetBootUnnamedModule(Object* m) { m_bootUnnamed = m; }
    const std::unordered_map<std::string, Object*>& PackageModules() const { return m_packageModules; }
    // The modules of an archived boot layer, by package, as DefineModule would have recorded them.
    void DefineArchivedModules(VmThread& t, const std::vector<std::pair<std::string, Object*>>& modules);
    Object* ModuleOf(VmThread& t, RClass* c);
    void SystemLoaderReady(VmThread& t);

private:
    struct PairHash {
        usize operator()(const std::pair<RClass*, JMethod*>& p) const {
            return std::hash<void*>()(p.first) * 31 + std::hash<void*>()(p.second);
        }
    };

    bool CallJni(VmThread& t, JMethod* m, const u64* args, u32 argc, u64& result);

public:
    // A JNI native compiled code calls again: once its first call bound it, it runs without the VM lock.
    static bool TryCallBound(VmThread& t, JMethod* m, const u64* args, u32 argc, u64& result);

private:
    void* FindJniEntry(JMethod* m);
    bool OnLibraryLoaded(VmThread& t, void* library);

    Vm& m_vm;
    std::unordered_map<std::string, void*> m_libraryByName;
    std::unordered_map<std::pair<RClass*, JMethod*>, JMethod*, PairHash> m_varHandleTargets;
    std::unordered_map<std::string, NativeFn> m_registry;
    std::unordered_set<NativeFn> m_leaves;
    std::vector<NativeFn> m_byMethod;
    std::vector<u8> m_resolved;
    std::vector<void*> m_libraries;
    std::unordered_map<std::string, void*> m_jniSymbols;
    std::unordered_set<std::string> m_reportedMissing;
    std::vector<Object*> m_globalRefs;
    static constexpr u32 HandleChunkBits = 10;
    static constexpr u32 HandleChunk = 1u << HandleChunkBits;
    std::vector<std::unique_ptr<Object*[]>> m_handleChunks;
    std::vector<u32> m_freeHandles;
    u32 m_handleCount = 0;
    std::mutex m_handleLock;
    std::unordered_map<std::string, Object*> m_packageModules;
    Object* m_javaBase = nullptr;
    Object* m_bootUnnamed = nullptr;
};

// Natives are registered per area of the class library.
void RegisterLangNatives(Natives& n);
void RegisterUnsafeNatives(Natives& n);
void RegisterIoNatives(Natives& n);
void RegisterMiscNatives(Natives& n);
void RegisterReflectNatives(Natives& n);
void RegisterZipNatives(Natives& n);
void RegisterInvokeNatives(Natives& n);
void RegisterNioFsNatives(Natives& n);
void RegisterManagementNatives(Natives& n);
void RegisterNetNatives(Natives& n);
void RegisterProcessNatives(Natives& n);
void RegisterPlatformNatives(Natives& n);
void RegisterHostLocaleNatives(Natives& n);
void RegisterForeignNatives(Natives& n);
void RegisterModuleNatives(Natives& n);
void RegisterMscapiNatives(Natives& n);
void RegisterToolNatives(Natives& n);

// Helpers for native implementations.
inline Object* ArgRef(const u64* args, u32 i) { return reinterpret_cast<Object*>(args[i]); }
inline i32 ArgInt(const u64* args, u32 i) { return i32(u32(args[i])); }
inline i64 ArgLong(const u64* args, u32 i) { return i64(args[i]); }
inline u64 Ret(const void* p) { return reinterpret_cast<u64>(p); }
inline u64 RetInt(i32 v) { return u64(i64(v)); }
inline u64 RetLong(i64 v) { return u64(v); }

} // namespace Rift::Runtime
