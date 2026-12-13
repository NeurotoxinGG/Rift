#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Runtime/NativeSupport.h"
#include "Rift/Universe/ProxyGenerator.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Rift::Runtime {

Object* BoxValue(VmThread& t, BasicType bt, u64 v);
bool UnboxValue(VmThread& t, Object* o, BasicType want, u64& out);

namespace {

u64 Noop(VmThread&, const u64*) { return 0; }
u64 Null(VmThread&, const u64*) { return 0; }
u64 False(VmThread&, const u64*) { return 0; }

// java.lang.ClassLoader

u64 FindLoadedClass0(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    std::string name = Utf8(t, ArgRef(a, 1));
    std::replace(name.begin(), name.end(), '.', '/');
    if (name.empty() || name[0] == '[')
        return 0;
    JClass* c = vm.U().Lookup(name);
    return c ? Ret(vm.Mirror(t, vm.Class(c))) : 0;
}

// ProxyGenerator.generateProxyClass(loader, name, interfaces, flags): the class file of Rift's own proxy class for the
// interfaces, so the class library never generates proxy bytecode; defining it hands out the class a build made.
u64 GenerateProxyClass(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* list = ArgRef(a, 2);
    if (!list)
        return Throw(t, "java/lang/NullPointerException", "interfaces");
    JMethod* toArray = vm.Dispatch(list->klass, vm.Method("java/util/List", "toArray", "()[Ljava/lang/Object;"));
    auto* array = toArray ? reinterpret_cast<Array*>(vm.Call(t, toArray, {u64(list)})) : nullptr;
    if (t.exception)
        return 0;
    std::vector<JClass*> interfaces;
    for (i32 i = 0; array && i < array->length; ++i)
        if (RClass* c = vm.FromMirror(array->Elements<Object*>()[i]))
            interfaces.push_back(c->jc);
    std::vector<u8> bytes = ProxyBytes(vm.U(), interfaces);
    auto* out = static_cast<Array*>(vm.NewArray(t, vm.wk.byteArray, i32(bytes.size())));
    if (!out)
        return 0;
    std::memcpy(out->Elements<u8>(), bytes.data(), bytes.size());
    return Ret(out);
}

u64 FindBootstrapClass(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    std::string name = Utf8(t, ArgRef(a, 0));
    std::replace(name.begin(), name.end(), '.', '/');
    Symbol s = vm.Sym().Intern(name);
    JClass* c = vm.U().Lookup(s);
    if (!c || !vm.GetClassPath().IsLibraryClass(s)) {
        vm.Trace(std::format("no bootstrap class {}", name));
        return 0;
    }
    return Ret(vm.Mirror(t, vm.Class(c)));
}

Object* Define(VmThread& t, const u8* data, i32 len) {
    Vm& vm = V(t);
    std::string err;
    // A proxy class the build made ahead of time stands in for the one the class library generated.
    std::vector<std::string> interfaces;
    if (ProxyInterfaces({data, usize(len)}, interfaces)) {
        std::vector<JClass*> classes;
        for (const std::string& n : interfaces)
            if (JClass* i = vm.U().Lookup(n))
                classes.push_back(i);
        if (classes.size() == interfaces.size()) {
            std::string name = ProxyName(vm.U(), classes);
            JClass* p = vm.U().Loaded(name);
            if (!p)
                p = vm.U().Lookup(name);
            if (p)
                return vm.Mirror(t, vm.Class(p));
        }
        if (std::getenv("RIFT_IMAGE_TRACE")) {
            std::string list;
            for (const std::string& n : interfaces)
                list += (list.empty() ? "" : ",") + n;
            std::fprintf(stderr, "[image] no proxy class built for %s\n", list.c_str());
        }
    }
    JClass* c = vm.U().DefineClass(std::vector<u8>(data, data + len), err);
    if (!c) {
        Throw(t, "java/lang/ClassFormatError", err);
        return nullptr;
    }
    return vm.Mirror(t, vm.Class(c));
}

u64 DefineClass1(VmThread& t, const u64* a) {
    auto* b = static_cast<Array*>(ArgRef(a, 2));
    return Ret(Define(t, b->Data() + ArgInt(a, 3), ArgInt(a, 4)));
}

u64 DefineClass0(VmThread& t, const u64* a) {
    auto* b = static_cast<Array*>(ArgRef(a, 3));
    return Ret(Define(t, b->Data() + ArgInt(a, 4), ArgInt(a, 5)));
}

// jdk.internal.loader

u64 GetSystemPackageNames(VmThread& t, const u64*) { return Ret(StringArray(t, {})); }

bool IsJdkLibrary(std::string_view n) {
    static const char* libs[] = {"java", "net", "nio", "zip", "jimage", "prefs", "verify", "management", "management_ext", "extnet",
                                 "sunmscapi", "j2pkcs11", "jsound", "awt", "fontmanager", "lcms", "mlib_image",
                                 "javajpeg", "splashscreen", "jaas", "sspi_bridge", "attach", "rmi", "instrument"};
    for (const char* l : libs)
        if (n == l || n == std::string(l) + ".dll")
            return true;
    return false;
}

u64 FindBuiltinLib(VmThread& t, const u64* a) {
    std::string n = Utf8(t, ArgRef(a, 0));
    usize slash = n.find_last_of("/\\");
    std::string base = slash == std::string::npos ? n : n.substr(slash + 1);
    return IsJdkLibrary(base) ? a[0] : 0;
}

u64 NativeLibrariesLoad(VmThread& t, const u64* a) {
    Object* impl = ArgRef(a, 0);
    std::string name = Utf8(t, ArgRef(a, 1));
    bool builtin = a[2] & 1;
    bool throwIfFail = a[3] & 1;
    Vm& vm = V(t);
    u32 handleOff = Off(t, "jdk/internal/loader/NativeLibraries$NativeLibraryImpl", "handle");
    u32 versionOff = Off(t, "jdk/internal/loader/NativeLibraries$NativeLibraryImpl", "jniVersion");
    if (builtin) {
        impl->At<i64>(handleOff) = 1;
        impl->At<i32>(versionOff) = 0x00150000;
        return 1;
    }
    if (!vm.Native().LoadNativeLibrary(t, name)) {
        if (t.exception)
            return 0;
        if (throwIfFail)
            return Throw(t, "java/lang/UnsatisfiedLinkError", "Can't load library: " + name);
        return 0;
    }
    impl->At<i64>(handleOff) = i64(reinterpret_cast<intptr_t>(vm.Native().LibraryHandle(name)));
    impl->At<i32>(versionOff) = 0x00010008;
    return 1;
}

u64 FindEntry0(VmThread& t, const u64* a) {
    if (ArgLong(a, 0) == 1)
        return 0;
    std::string name = Utf8(t, ArgRef(a, 1));
    return Ret(reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(a[0]), name.c_str())));
}

// java.util.TimeZone

u64 GetSystemTimeZoneId(VmThread& t, const u64*) {
    const char* tz = std::getenv("TZ");
    if (tz && *tz)
        return Ret(Str(t, tz));
    TIME_ZONE_INFORMATION info;
    GetTimeZoneInformation(&info);
    i32 minutes = -i32(info.Bias);
    if (minutes == 0)
        return Ret(Str(t, "UTC"));
    return Ret(Str(t, std::format("GMT{}{:02}:{:02}", minutes < 0 ? '-' : '+', std::abs(minutes) / 60,
                                  std::abs(minutes) % 60)));
}

u64 GetNamedCon(VmThread&, const u64*) { return 0; }

u64 DefineModule0(VmThread& t, const u64* a) {
    V(t).Native().DefineModule(t, ArgRef(a, 0), static_cast<Array*>(ArgRef(a, 4)));
    return 0;
}

u64 SetBootLoaderUnnamedModule0(VmThread& t, const u64* a) {
    V(t).Native().SetBootUnnamedModule(ArgRef(a, 0));
    return 0;
}

} // namespace


void Natives::OnInitialized(VmThread& t, RClass* c) {
    if (c->Name() == "jdk/internal/misc/UnsafeConstants") {
        u8* s = c->statics;
        Vm& vm = m_vm;
        auto set = [&](std::string_view field, i32 v, bool boolean) {
            u8* p = vm.StaticAddress(vm.FindField(c->jc, field));
            if (boolean)
                *p = u8(v);
            else
                *reinterpret_cast<i32*>(p) = v;
        };
        set("ADDRESS_SIZE0", 8, false);
        set("PAGE_SIZE", 4096, false);
        set("BIG_ENDIAN", 0, true);
        set("UNALIGNED_ACCESS", 1, true);
        set("DATA_CACHE_LINE_FLUSH_SIZE", 0, false);
        (void)s;
        (void)t;
    }
}

bool Natives::LoadNativeLibrary(VmThread& t, const std::string& path) {
    if (m_libraryByName.contains(path))
        return true;
    std::u16string w = Utf8ToUtf16(path);
    HMODULE h;
    {
        Blocking b(m_vm.Lock());
        h = LoadLibraryExW(reinterpret_cast<const wchar_t*>(w.c_str()), nullptr,
                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!h)
            h = LoadLibraryW(reinterpret_cast<const wchar_t*>(w.c_str()));
    }
    if (!h)
        return false;
    m_libraries.push_back(h);
    m_libraryByName[path] = h;
    m_vm.Trace(std::format("loaded library {}", path));
    return OnLibraryLoaded(t, h);
}

void* Natives::LibraryHandle(const std::string& path) {
    auto it = m_libraryByName.find(path);
    return it == m_libraryByName.end() ? nullptr : it->second;
}

u64 Natives::InvokeHandle(VmThread& t, JMethod* m, Symbol callDesc, const u64* args, u32 argc) {
    SymbolTable& sym = m_vm.Sym();
    Object* handle = reinterpret_cast<Object*>(args[0]);
    std::string_view owner = sym.Str(m->owner->name);
    if (owner == "java/lang/invoke/MethodHandle")
        return InvokeMethodHandle(t, sym.Str(m->name), callDesc, args, argc);
    if (owner != "java/lang/invoke/VarHandle") {
        m_vm.Throw(t, "java/lang/UnsupportedOperationException",
                   std::format("{}.{}{} is not supported", owner, sym.Str(m->name), sym.Str(callDesc)));
        return 0;
    }
    // Unwrap lazily initializing and indirect handles.
    while (true) {
        std::string_view cls = handle->klass->Name();
        if (cls == "java/lang/invoke/LazyInitializingVarHandle") {
            RClass* refc = m_vm.FromMirror(handle->At<Object*>(Off(t, cls, "refc")));
            if (refc && !m_vm.Initialize(t, refc))
                return 0;
            handle = handle->At<Object*>(Off(t, cls, "target"));
        } else if (cls == "java/lang/invoke/IndirectVarHandle") {
            m_vm.Throw(t, "java/lang/UnsupportedOperationException", "indirect var handles");
            return 0;
        } else {
            break;
        }
    }
    RClass* impl = handle->klass;
    auto key = std::make_pair(impl, m);
    auto it = m_varHandleTargets.find(key);
    JMethod* target;
    if (it != m_varHandleTargets.end()) {
        target = it->second;
    } else {
        target = nullptr;
        for (JClass* k = impl->jc; k && !target; k = k->super)
            for (JMethod& cand : k->methods)
                if (cand.name == m->name && cand.IsStatic() &&
                    sym.Str(cand.desc).starts_with("(Ljava/lang/invoke/VarHandle;")) {
                    target = &cand;
                    break;
                }
        m_varHandleTargets.emplace(key, target);
    }
    if (!target) {
        m_vm.Throw(t, "java/lang/UnsupportedOperationException",
                   std::format("{} does not support {}", impl->Name(), sym.Str(m->name)));
        return 0;
    }
    // Adapt the call-site types to the implementation's erased signature.
    std::vector<u64> av(args, args + argc);
    av[0] = Ret(handle);
    MethodDescIterator site(sym.Str(callDesc)), want(sym.Str(target->desc));
    TypeDesc st, wt;
    want.Next(wt);
    RootScope roots(t);
    for (u32 i = 1; i < argc; ++i) {
        if (!site.Next(st) || !want.Next(wt))
            break;
        bool sRef = IsReference(st.type), wRef = IsReference(wt.type);
        if (sRef && !wRef) {
            u64 out;
            if (!UnboxValue(t, reinterpret_cast<Object*>(av[i]), wt.type, out)) {
                m_vm.Throw(t, "java/lang/ClassCastException", "var handle argument type mismatch");
                return 0;
            }
            av[i] = out;
        } else if (!sRef && wRef) {
            av[i] = Ret(roots(BoxValue(t, st.type, av[i])));
        }
    }
    u64 r = m_vm.Call(t, target, av.data(), u32(av.size()));
    if (t.exception)
        return 0;
    BasicType siteRet = site.Return().type, implRet = want.Return().type;
    if (IsReference(siteRet) && !IsReference(implRet) && implRet != BasicType::Void)
        return Ret(BoxValue(t, implRet, r));
    if (!IsReference(siteRet) && siteRet != BasicType::Void && IsReference(implRet)) {
        u64 out = 0;
        UnboxValue(t, reinterpret_cast<Object*>(r), siteRet, out);
        return out;
    }
    return r;
}

void RegisterMiscNatives(Natives& n) {
    constexpr std::string_view L = "java/lang/ClassLoader";
    n.Register(L, "registerNatives", "()V", Noop);
    // Rift writes proxy classes itself, so the generator's class file constants are never needed.
    n.Register("java/lang/reflect/ProxyGenerator", "<clinit>", "()V", Noop);
    n.Register("java/lang/reflect/ProxyGenerator", "generateProxyClass",
               "(Ljava/lang/ClassLoader;Ljava/lang/String;Ljava/util/List;I)[B", GenerateProxyClass);
    n.Register(L, "findLoadedClass0", "(Ljava/lang/String;)Ljava/lang/Class;", FindLoadedClass0);
    n.Register(L, "findBootstrapClass", "(Ljava/lang/String;)Ljava/lang/Class;", FindBootstrapClass);
    n.Register(L, "defineClass1",
               "(Ljava/lang/ClassLoader;Ljava/lang/String;[BIILjava/security/ProtectionDomain;Ljava/lang/String;)"
               "Ljava/lang/Class;",
               DefineClass1);
    n.Register(L, "defineClass0",
               "(Ljava/lang/ClassLoader;Ljava/lang/Class;Ljava/lang/String;[BIILjava/security/ProtectionDomain;ZI"
               "Ljava/lang/Object;)Ljava/lang/Class;",
               DefineClass0);

    constexpr std::string_view M = "java/lang/Module";
    n.Register(M, "defineModule0", "", DefineModule0);
    n.Register(M, "addReads0", "", Noop);
    n.Register(M, "addExports0", "", Noop);
    n.Register(M, "addExportsToAll0", "", Noop);
    n.Register(M, "addExportsToAllUnnamed0", "", Noop);

    n.Register("jdk/internal/loader/BootLoader", "getSystemPackageNames", "()[Ljava/lang/String;",
               GetSystemPackageNames);
    n.Register("jdk/internal/loader/BootLoader", "getSystemPackageLocation", "(Ljava/lang/String;)Ljava/lang/String;",
               Null);
    n.Register("jdk/internal/loader/BootLoader", "setBootLoaderUnnamedModule0", "(Ljava/lang/Module;)V",
               SetBootLoaderUnnamedModule0);
    n.Register("jdk/internal/loader/NativeLibraries", "findBuiltinLib", "(Ljava/lang/String;)Ljava/lang/String;",
               FindBuiltinLib);
    n.Register("jdk/internal/loader/NativeLibraries", "load", "", NativeLibrariesLoad);
    n.Register("jdk/internal/loader/NativeLibraries", "unload", "", Noop);
    n.Register("jdk/internal/loader/NativeLibrary", "findEntry0", "(JLjava/lang/String;)J", FindEntry0);

    n.Register("java/lang/invoke/MethodHandleNatives", "registerNatives", "()V", Noop);
    n.Register("java/lang/invoke/MethodHandleNatives", "getNamedCon", "(I[Ljava/lang/Object;)I", GetNamedCon);
    n.Register("jdk/internal/misc/PreviewFeatures", "isPreviewEnabled", "()Z", False);
    n.Register("java/util/TimeZone", "getSystemTimeZoneID", "(Ljava/lang/String;)Ljava/lang/String;",
               GetSystemTimeZoneId);
    n.Register("java/util/TimeZone", "getSystemGMTOffsetID", "()Ljava/lang/String;", GetSystemTimeZoneId);
}

} // namespace Rift::Runtime
