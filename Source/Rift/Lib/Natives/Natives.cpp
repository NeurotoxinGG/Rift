#include "Rift/Lib/Natives/Natives.h"
#include "Rift/Lib/Natives/Desktop/Desktop.h"

#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Lib/StdLib.h"
#include "Rift/Lib/Natives/Support.h"

#include <cstdio>
#include <format>

namespace Rift::Runtime {

Natives::Natives(Vm& vm) : m_vm(vm) {
    RegisterLangNatives(*this);
    RegisterUnsafeNatives(*this);
    RegisterIoNatives(*this);
    RegisterMiscNatives(*this);
    RegisterReflectNatives(*this);
    RegisterZipNatives(*this);
    RegisterInvokeNatives(*this);
    RegisterNioFsNatives(*this);
    RegisterManagementNatives(*this);
    RegisterNetNatives(*this);
    RegisterProcessNatives(*this);
    RegisterPlatformNatives(*this);
    RegisterHostLocaleNatives(*this);
    RegisterForeignNatives(*this);
    RegisterModuleNatives(*this);
    RegisterMscapiNatives(*this);
    RegisterToolNatives(*this);
    RegisterAwtNatives(*this);
    Lib::RegisterStdLib(*this);
    // For auditing which class library natives Rift implements.
    if (const char* path = std::getenv("RIFT_DUMP_NATIVES"))
        if (FILE* f = std::fopen(path, "w")) {
            for (const auto& [key, fn] : m_registry)
                std::fprintf(f, "%s\n", key.c_str());
            std::fclose(f);
        }
}

Natives::~Natives() = default;

void Natives::Register(std::string_view owner, std::string_view name, std::string_view desc, NativeFn fn) {
    m_registry[std::format("{}.{}{}", owner, name, desc)] = fn;
}

NativeFn Natives::Find(JMethod* m) {
    if (m_resolved.size() <= m->id) {
        m_resolved.resize(usize(m->id) + 4096, 0);
        m_byMethod.resize(usize(m->id) + 4096, nullptr);
    }
    if (m_resolved[m->id])
        return m_byMethod[m->id];
    m_resolved[m->id] = 1;
    SymbolTable& sym = m_vm.Sym();
    std::string key = std::format("{}.{}", sym.Str(m->owner->name), sym.Str(m->name));
    auto it = m_registry.find(key + std::string(sym.Str(m->desc)));
    if (it == m_registry.end())
        it = m_registry.find(key);
    NativeFn fn = it == m_registry.end() ? nullptr : it->second;
    // The JDK's initIDs natives only cache JNI field and method ids, which Rift never needs.
    auto jdk = [](std::string_view n) {
        return n.starts_with("java/") || n.starts_with("javax/") || n.starts_with("sun/") || n.starts_with("jdk/");
    };
    if (!fn && (m->access & AccNative) && sym.Str(m->name) == "initIDs" && sym.Str(m->desc) == "()V" &&
        jdk(sym.Str(m->owner->name)))
        fn = [](VmThread&, const u64*) -> u64 { return 0; };
    m_byMethod[m->id] = fn;
    return fn;
}

u64 Natives::CallUnbound(VmThread& t, JMethod* m, const u64* args, u32 argc) {
    if (u64 r; CallJni(t, m, args, argc, r))
        return r;
    if (t.exception)
        return 0;
    SymbolTable& sym = m_vm.Sym();
    std::string name = std::format("{}.{}{}", sym.Str(m->owner->name), sym.Str(m->name), sym.Str(m->desc));
    if (m_reportedMissing.insert(name).second && m_vm.Tracing())
        std::fprintf(stderr, "rift: missing native %s\n", name.c_str());
    m_vm.Throw(t, "java/lang/UnsatisfiedLinkError", name);
    return 0;
}

Object* Natives::NewMultiArray(VmThread& t, RClass* c, std::span<const i32> dims) {
    for (i32 d : dims)
        if (d < 0) {
            m_vm.Throw(t, "java/lang/NegativeArraySizeException", std::to_string(d));
            return nullptr;
        }
    RootScope roots(t);
    Array* a = static_cast<Array*>(roots(m_vm.NewArray(t, c, dims[0])));
    if (!a || dims.size() == 1)
        return a;
    for (i32 i = 0; i < dims[0]; ++i) {
        Object* sub = NewMultiArray(t, c->component, dims.subspan(1));
        if (!sub)
            return nullptr;
        a->Elements<Object*>()[i] = sub;
    }
    return a;
}

u32 Natives::NewHandle(Object* o) {
    std::lock_guard lock(m_handleLock);
    u32 h;
    if (!m_freeHandles.empty()) {
        h = m_freeHandles.back();
        m_freeHandles.pop_back();
    } else {
        if (m_handleCount == 0)
            m_handleCount = 1;
        h = m_handleCount++;
        if ((h >> HandleChunkBits) >= m_handleChunks.size())
            m_handleChunks.push_back(std::make_unique<Object*[]>(HandleChunk));
    }
    m_handleChunks[h >> HandleChunkBits][h & (HandleChunk - 1)] = o;
    return h;
}

void Natives::FreeHandle(u32 h) {
    if (!h)
        return;
    std::lock_guard lock(m_handleLock);
    m_handleChunks[h >> HandleChunkBits][h & (HandleChunk - 1)] = nullptr;
    m_freeHandles.push_back(h);
}

void Natives::ForEachRoot(const std::function<void(Object*&)>& f) {
    for (Object*& o : m_globalRefs)
        if (o)
            f(o);
    for (u32 h = 1; h < m_handleCount; ++h)
        if (Object*& o = m_handleChunks[h >> HandleChunkBits][h & (HandleChunk - 1)])
            f(o);
    for (auto& [k, m] : m_packageModules)
        f(m);
    if (m_javaBase)
        f(m_javaBase);
    if (m_bootUnnamed)
        f(m_bootUnnamed);
}

void ForwardMembers(const std::function<Object*(Object*)>& forward);

void JniForwardWeak(const std::function<Object*(Object*)>& forward);

void Natives::ProcessWeak(const std::function<Object*(Object*)>& forward) {
    ForwardMembers(forward);
    JniForwardWeak(forward);
}

namespace {

std::string_view PackageOf(std::string_view name) {
    usize slash = name.rfind('/');
    return slash == std::string_view::npos ? std::string_view{} : name.substr(0, slash);
}

} // namespace

Object* Natives::ModuleOf(VmThread& t, RClass* c) {
    while (c->isArray)
        c = c->component;
    if (c->isPrimitive)
        return m_javaBase;
    bool library = m_vm.GetClassPath().IsLibraryClass(c->jc->name) || !c->jc->file;
    auto it = m_packageModules.find(std::string(PackageOf(c->Name())));
    if (it != m_packageModules.end())
        return it->second;
    if (library || !m_vm.SystemLoader())
        return m_javaBase ? m_bootUnnamed : nullptr;
    return m_vm.SystemLoader()->At<Object*>(Off(t, "java/lang/ClassLoader", "unnamedModule"));
}

void Natives::OnMirrorCreated(VmThread& t, RClass* c, Object* mirror) {
    if (Object* m = ModuleOf(t, c))
        mirror->At<Object*>(Off(t, "java/lang/Class", "module")) = m;
}

void Natives::DefineModule(VmThread& t, Object* module, Array* packages) {
    Object* nameObj = module->At<Object*>(Off(t, "java/lang/Module", "name"));
    std::string name = nameObj ? m_vm.StringUtf8(nameObj) : "";
    for (i32 i = 0; packages && i < packages->length; ++i) {
        std::string pkg = m_vm.StringUtf8(packages->Elements<Object*>()[i]);
        std::replace(pkg.begin(), pkg.end(), '.', '/');
        m_packageModules[pkg] = module;
    }
    if (name == "java.base")
        m_javaBase = module;
    u32 moduleOff = Off(t, "java/lang/Class", "module");
    m_vm.ForEachClass([&](RClass& c) {
        if (c.mirror && !c.mirror->At<Object*>(moduleOff))
            c.mirror->At<Object*>(moduleOff) = ModuleOf(t, &c);
    });
}

void Natives::DefineArchivedModules(VmThread& t, const std::vector<std::pair<std::string, Object*>>& modules) {
    u32 nameOff = Off(t, "java/lang/Module", "name");
    for (auto& [pkg, module] : modules) {
        m_packageModules[pkg] = module;
        if (Object* n = module->At<Object*>(nameOff); n && m_vm.StringUtf8(n) == "java.base")
            m_javaBase = module;
    }
    u32 moduleOff = Off(t, "java/lang/Class", "module");
    m_vm.ForEachClass([&](RClass& c) {
        if (c.mirror && !c.mirror->At<Object*>(moduleOff))
            c.mirror->At<Object*>(moduleOff) = ModuleOf(t, &c);
    });
}

void Natives::SystemLoaderReady(VmThread& t) {
    u32 moduleOff = Off(t, "java/lang/Class", "module");
    u32 loaderOff = Off(t, "java/lang/Class", "classLoader");
    m_vm.ForEachClass([&](RClass& c) {
        RClass* e = &c;
        while (e->isArray)
            e = e->component;
        if (!c.mirror || e->isPrimitive || !e->jc->file || m_vm.GetClassPath().IsLibraryClass(e->jc->name))
            return;
        c.mirror->At<Object*>(loaderOff) = m_vm.SystemLoader();
        c.mirror->At<Object*>(moduleOff) = ModuleOf(t, &c);
    });
}

bool Natives::IsDaemon(Vm& vm, Object* javaThread) {
    static JField* holder = nullptr;
    static JField* daemon = nullptr;
    if (!holder) {
        holder = vm.FindField(vm.wk.thread->jc, "holder");
        daemon = vm.FindField(vm.U().Lookup("java/lang/Thread$FieldHolder"), "daemon");
    }
    if (!holder || !daemon)
        return false;
    Object* h = javaThread->At<Object*>(vm.FieldOffset(holder));
    return h && h->At<u8>(vm.FieldOffset(daemon));
}

void Natives::FillInStackTrace(VmThread& t, Object* throwable) {
    static JField* backtrace = nullptr;
    static JField* depth = nullptr;
    if (!backtrace) {
        backtrace = m_vm.FindField(m_vm.U().Lookup("java/lang/Throwable"), "backtrace");
        depth = m_vm.FindField(m_vm.U().Lookup("java/lang/Throwable"), "depth");
    }
    std::vector<i64> frames;
    bool skipping = true;
    for (auto [m, bci] : VirtualFrames(t.top)) {
        if (skipping) {
            std::string_view name = m_vm.Sym().Str(m->name);
            if (name == "fillInStackTrace" || (name == "<init>" && m_vm.IsInstance(throwable, m_vm.Class(m->owner))))
                continue;
            skipping = false;
        }
        frames.push_back(i64(m->id) << 32 | bci);
        // HotSpot's MaxJavaStackTraceDepth: a trace keeps the innermost frames.
        if (frames.size() == 1024)
            break;
    }
    RClass* longArray = m_vm.ArrayClass(m_vm.PrimitiveClass(BasicType::Long));
    RootScope roots(t);
    roots(throwable);
    Array* a = m_vm.NewArray(t, longArray, i32(frames.size()));
    if (!a)
        return;
    std::memcpy(a->Data(), frames.data(), frames.size() * 8);
    throwable->At<Object*>(m_vm.FieldOffset(backtrace)) = a;
    if (depth)
        throwable->At<i32>(m_vm.FieldOffset(depth)) = i32(frames.size());
}

void Natives::PrintBacktrace(VmThread&, Object* throwable) {
    JField* backtrace = m_vm.FindField(m_vm.U().Lookup("java/lang/Throwable"), "backtrace");
    auto* a = throwable->At<Array*>(m_vm.FieldOffset(backtrace));
    if (!a || !a->klass->isArray || a->klass->elemType != BasicType::Long)
        return;
    std::vector<JMethod*> methods(m_vm.U().MethodCount() + 1, nullptr);
    for (JClass* c : m_vm.U().Classes())
        for (JMethod& m : c->methods)
            if (m.id < methods.size())
                methods[m.id] = &m;
    for (i32 i = 0; i < a->length; ++i) {
        i64 e = a->Elements<i64>()[i];
        u32 id = u32(e >> 32), bci = u32(e);
        JMethod* m = id < methods.size() ? methods[id] : nullptr;
        if (m)
            std::fprintf(stderr, "    at %s.%s%s @%u\n", std::string(m_vm.Sym().Str(m->owner->name)).c_str(),
                         std::string(m_vm.Sym().Str(m->name)).c_str(), std::string(m_vm.Sym().Str(m->desc)).c_str(),
                         bci);
    }
}

} // namespace Rift::Runtime
