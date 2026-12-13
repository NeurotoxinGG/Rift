#include "Rift/Runtime/HeapArchive.h"

#include "Rift/Lib/Natives/Natives.h"
#include "Rift/Runtime/Object.h"
#include "Rift/Runtime/Vm.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Runtime {

namespace {

constexpr u32 Magic = 0x31414852; // "RHA1"

// The static fields the class library reads back with CDS.initializeFromArchive.
constexpr std::string_view ArchivedFields[][2] = {
    {"java/lang/Integer$IntegerCache", "archivedCache"},
    {"java/lang/Long$LongCache", "archivedCache"},
    {"java/lang/Byte$ByteCache", "archivedCache"},
    {"java/lang/Short$ShortCache", "archivedCache"},
    {"java/lang/Character$CharacterCache", "archivedCache"},
    {"java/util/jar/Attributes$Name", "KNOWN_NAMES"},
    {"sun/util/locale/BaseLocale", "constantBaseLocales"},
    {"jdk/internal/module/ArchivedModuleGraph", "archivedModuleGraph"},
    {"java/util/ImmutableCollections", "archivedObjects"},
    {"java/lang/ModuleLayer", "EMPTY_LAYER"},
    {"java/lang/module/Configuration", "EMPTY_CONFIGURATION"},
    {"jdk/internal/math/FDBigInteger", "archivedCaches"},
    {"jdk/internal/loader/ArchivedClassLoaders", "archivedClassLoaders"},
    {"jdk/internal/module/ArchivedBootLayer", "archivedBootLayer"},
    {"java/lang/Module$ArchivedData", "archivedData"},
};

// StaticConstant names an object the runtime already has, by class and static field: Boolean.TRUE and FALSE.
enum Kind : u8 { Plain, ArrayObject, Mirror, StaticConstant };

usize StaticSize(BasicType t) {
    switch (t) {
    case BasicType::Boolean:
    case BasicType::Byte:
        return 1;
    case BasicType::Char:
    case BasicType::Short:
        return 2;
    case BasicType::Int:
    case BasicType::Float:
        return 4;
    default:
        return 8;
    }
}

struct Writer {
    std::vector<u8>& out;
    void U8(u8 v) { out.push_back(v); }
    void U32(u32 v) { out.insert(out.end(), reinterpret_cast<u8*>(&v), reinterpret_cast<u8*>(&v) + 4); }
    void Str(std::string_view s) {
        U32(u32(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    }
    void Bytes(const u8* p, usize n) { out.insert(out.end(), p, p + n); }
};

struct Reader {
    std::span<const u8> in;
    usize at = 0;
    bool ok = true;
    u8 U8() { return at < in.size() ? in[at++] : (ok = false, u8(0)); }
    u32 U32() {
        if (in.size() - at < 4 || at > in.size())
            return ok = false, 0;
        u32 v;
        std::memcpy(&v, in.data() + at, 4);
        at += 4;
        return v;
    }
    std::span<const u8> Bytes(usize n) {
        if (at > in.size() || in.size() - at < n)
            return ok = false, std::span<const u8>{};
        auto s = in.subspan(at, n);
        at += n;
        return s;
    }
    std::string_view Str() {
        auto s = Bytes(U32());
        return {reinterpret_cast<const char*>(s.data()), s.size()};
    }
};

// The class an enum constant belongs to: the subclass of java.lang.Enum, not a constant's own body class.
RClass* EnumClassOf(RClass* c) {
    for (RClass* k = c; k && k->super; k = k->super)
        if (k->super->Name() == "java/lang/Enum")
            return k;
    return nullptr;
}

std::string ClassKey(RClass* c) {
    if (c->isPrimitive)
        return std::string("#") + char('0' + u8(c->elemType));
    return std::string(c->Name());
}

RClass* ClassFromKey(Vm& vm, std::string_view key) {
    if (key.size() == 2 && key[0] == '#')
        return vm.PrimitiveClass(BasicType(key[1] - '0'));
    return vm.Class(key);
}

// Hidden and spun classes have no name the next process can find them by.
bool Generated(std::string_view name) {
    return name.find("$$Lambda") != std::string_view::npos || name.find("LambdaForm$") != std::string_view::npos ||
           name.find("/0x") != std::string_view::npos;
}

u32 HashOf(Vm& vm, Object* o) {
    if (o->flags & LockBit)
        return vm.IdentityHash(o);
    return (o->flags & HashMask) >> HashShift;
}

} // namespace

bool HeapArchive::Dump(Vm& vm, VmThread& t, std::vector<u8>& out, std::string& why) {
    // The library's own hooks drop what must not be saved: class paths, caches and lock maps.
    if (JMethod* m = vm.Method("java/lang/Class", "resetArchivedStates", "()V"))
        vm.Call(t, m, nullptr, 0);
    RClass* holder = vm.Class("jdk/internal/loader/ArchivedClassLoaders");
    JField* loadersField = holder ? vm.FindField(holder->jc, "archivedClassLoaders") : nullptr;
    const char* names[3] = {"bootLoader", "platformLoader", "appLoader"};
    // Read again after every call into Java: a collection may move the loaders.
    auto loaderAt = [&](int i) -> Object* {
        Object* loaders = loadersField ? *reinterpret_cast<Object**>(vm.StaticAddress(loadersField)) : nullptr;
        return loaders ? loaders->At<Object*>(vm.FieldOffset(vm.FindField(holder->jc, names[i]))) : nullptr;
    };
    if (!loaderAt(0)) {
        why = "the built-in class loaders were not recorded";
        return false;
    }
    RClass* arrayList = vm.Class("java/util/ArrayList");
    JMethod* listInit = vm.Method("java/util/ArrayList", "<init>", "()V");
    u32 classesOff = vm.FieldOffset(vm.FindField(vm.Class("java/lang/ClassLoader")->jc, "classes"));
    for (int i = 0; i < 3; ++i) {
        if (!loaderAt(i))
            continue;
        for (const char* owner : {"java/lang/ClassLoader", "java/security/SecureClassLoader",
                                  "jdk/internal/loader/BuiltinClassLoader"})
            if (JMethod* m = vm.Method(owner, "resetArchivedStates", "()V"))
                vm.Call(t, m, {Ret(loaderAt(i))});
        // Classes are defined again as the program loads them.
        RootScope scope(t);
        Object* fresh = scope(vm.New(t, arrayList));
        vm.Call(t, listInit, {Ret(fresh)});
        loaderAt(i)->At<Object*>(classesOff) = t.roots.back();
    }
    Object* builtin[3] = {loaderAt(0), loaderAt(1), loaderAt(2)};
    if (t.exception) {
        why = "resetting archived state threw";
        return false;
    }
    // From here on nothing allocates, so raw pointers stay valid.
    std::vector<Object*> objects;
    std::unordered_map<Object*, u32> index;
    std::vector<RClass*> classes;
    std::unordered_map<RClass*, u32> classIndex;
    auto classOf = [&](RClass* c) {
        auto [it, inserted] = classIndex.try_emplace(c, u32(classes.size()));
        if (inserted)
            classes.push_back(c);
        return it->second;
    };
    RClass* threadClass = vm.wk.thread;
    RClass* groupClass = vm.Class("java/lang/ThreadGroup");
    RClass* loaderClass = vm.Class("java/lang/ClassLoader");
    RClass* fdClass = vm.Class("java/io/FileDescriptor");
    std::string rejected;
    auto add = [&](Object* o, std::string_view from) -> u32 {
        if (!o)
            return 0;
        if (auto it = index.find(o); it != index.end())
            return it->second + 1;
        RClass* c = o->klass;
        bool loader = vm.IsAssignable(c, loaderClass);
        if (rejected.empty() &&
            (vm.IsAssignable(c, threadClass) || (groupClass && vm.IsAssignable(c, groupClass)) ||
             c->refKind != RefKind::None || c == fdClass || c->Name().find("NativeLibraryImpl") != std::string::npos ||
             Generated(c->Name()) ||
             (loader && o != builtin[0] && o != builtin[1] && o != builtin[2])))
            rejected = std::format("{} reached from {}", c->Name(), from);
        index.emplace(o, u32(objects.size()));
        objects.push_back(o);
        return u32(objects.size());
    };
    std::vector<std::tuple<RClass*, JField*, Object*>> roots;
    for (auto [owner, field] : ArchivedFields) {
        RClass* c = vm.Class(owner);
        JField* f = c ? vm.FindField(c->jc, field) : nullptr;
        if (!f || c->init != InitState::Initialized)
            continue;
        if (Object* o = *reinterpret_cast<Object**>(vm.StaticAddress(f))) {
            roots.emplace_back(c, f, o);
            add(o, owner);
        }
    }
    // Package to module, as the runtime learned it while the library defined its modules.
    std::vector<std::pair<std::string, Object*>> packages(vm.Native().PackageModules().begin(),
                                                           vm.Native().PackageModules().end());
    std::sort(packages.begin(), packages.end());
    for (auto& [pkg, module] : packages)
        add(module, "the module of " + pkg);
    RClass* klass = vm.wk.klass;
    RClass* boolean = vm.Class("java/lang/Boolean");
    auto staticRef = [&](RClass* c, std::string_view name) {
        JField* f = vm.FindField(c->jc, name);
        return f ? *reinterpret_cast<Object**>(vm.StaticAddress(f)) : nullptr;
    };
    // Enum constants keep their identity: an enum class the runtime has not initialized when the archive is
    // restored takes its whole static state from the archive instead of running its initializer.
    std::vector<RClass*> enums;
    std::unordered_set<RClass*> enumSet;
    std::vector<u8> body;
    Writer w{body};
    // Objects are written in discovery order; each one's references can add more.
    for (usize i = 0; i < objects.size(); ++i) {
        Object* o = objects[i];
        RClass* c = o->klass;
        std::string from(c->Name());
        if (c == klass) {
            RClass* mirrored = vm.FromMirror(o);
            if (mirrored && !mirrored->isPrimitive && Generated(mirrored->Name()) && rejected.empty())
                rejected = std::format("hidden class {}", mirrored->Name());
            w.U8(Mirror);
            w.U32(classOf(mirrored));
            w.U32(HashOf(vm, o));
            continue;
        }
        if (c == boolean) {
            w.U8(StaticConstant);
            w.U32(classOf(c));
            w.Str(o == staticRef(c, "TRUE") ? "TRUE" : "FALSE");
            continue;
        }
        if (RClass* e = EnumClassOf(c); e && enumSet.insert(e).second) {
            enums.push_back(e);
            classOf(e);
            for (JField& f : e->jc->fields)
                if (f.IsStatic() && (f.type == BasicType::Object || f.type == BasicType::Array))
                    add(*reinterpret_cast<Object**>(vm.StaticAddress(&f)), e->Name());
        }
        if (c->isArray) {
            auto* a = static_cast<Array*>(o);
            w.U8(ArrayObject);
            w.U32(classOf(c));
            w.U32(HashOf(vm, o));
            w.U32(u32(a->length));
            if (c->component->isPrimitive) {
                w.Bytes(a->Data(), usize(a->length) << c->elemShift);
            } else {
                for (i32 k = 0; k < a->length; ++k)
                    w.U32(add(a->Elements<Object*>()[k], from));
            }
            continue;
        }
        w.U8(Plain);
        w.U32(classOf(c));
        w.U32(HashOf(vm, o));
        std::vector<u8> fields(reinterpret_cast<u8*>(o) + ObjectHeaderSize, reinterpret_cast<u8*>(o) + c->instanceSize);
        for (u32 off : c->refOffsets) {
            u64 ref = add(o->At<Object*>(off), from);
            std::memcpy(fields.data() + off - ObjectHeaderSize, &ref, 8);
        }
        w.Bytes(fields.data(), fields.size());
    }
    if (!rejected.empty()) {
        why = "cannot archive " + rejected;
        return false;
    }
    Writer o{out};
    o.U32(Magic);
    o.U32(u32(classes.size()));
    for (RClass* c : classes) {
        o.Str(ClassKey(c));
        o.U32(c->isArray || c->isPrimitive ? 0 : c->instanceSize);
    }
    o.U32(u32(objects.size()));
    o.Bytes(body.data(), body.size());
    u32 interned = 0;
    for (Object* s : objects)
        interned += s->klass == vm.wk.string && vm.IsInterned(s);
    o.U32(interned);
    for (usize i = 0; i < objects.size(); ++i)
        if (objects[i]->klass == vm.wk.string && vm.IsInterned(objects[i]))
            o.U32(u32(i));
    // The classes each root reaches, in discovery order.
    auto reach = [&](std::vector<u32> work) {
        std::vector<u32> out;
        std::unordered_set<u32> seenObjects(work.begin(), work.end()), seenClasses;
        for (usize k = 0; k < work.size(); ++k) {
            Object* x = objects[work[k]];
            RClass* c = x->klass;
            if (!c->isArray && c != klass && c != boolean && seenClasses.insert(classOf(c)).second)
                out.push_back(classOf(c));
            auto visit = [&](Object* y) {
                if (y && seenObjects.insert(index[y]).second)
                    work.push_back(index[y]);
            };
            if (c == klass || c == boolean)
                continue;
            if (c->isArray) {
                if (!c->component->isPrimitive)
                    for (i32 e = 0; e < static_cast<Array*>(x)->length; ++e)
                        visit(static_cast<Array*>(x)->Elements<Object*>()[e]);
            } else {
                for (u32 off : c->refOffsets)
                    visit(x->At<Object*>(off));
            }
        }
        return out;
    };
    o.U32(u32(roots.size()));
    for (auto& [c, f, obj] : roots) {
        o.Str(c->Name());
        o.Str(vm.Sym().Str(f->name));
        o.U32(index[obj]);
        std::vector<u32> cls = reach({index[obj]});
        o.U32(u32(cls.size()));
        for (u32 k : cls)
            o.U32(k);
    }
    o.U32(u32(packages.size()));
    std::vector<u32> moduleObjects;
    for (auto& [pkg, module] : packages) {
        o.Str(pkg);
        o.U32(index[module]);
        moduleObjects.push_back(index[module]);
    }
    std::sort(moduleObjects.begin(), moduleObjects.end());
    moduleObjects.erase(std::unique(moduleObjects.begin(), moduleObjects.end()), moduleObjects.end());
    std::vector<u32> moduleClasses = reach(moduleObjects);
    o.U32(u32(moduleClasses.size()));
    for (u32 k : moduleClasses)
        o.U32(k);
    o.U32(u32(enums.size()));
    for (RClass* e : enums) {
        o.U32(classOf(e));
        u32 n = 0;
        for (JField& f : e->jc->fields)
            n += f.IsStatic();
        o.U32(n);
        for (JField& f : e->jc->fields) {
            if (!f.IsStatic())
                continue;
            o.Str(vm.Sym().Str(f.name));
            u8* at = vm.StaticAddress(&f);
            if (f.type == BasicType::Object || f.type == BasicType::Array) {
                Object* v = *reinterpret_cast<Object**>(at);
                o.U32(v ? index[v] + 1 : 0);
            } else {
                u64 raw = 0;
                std::memcpy(&raw, at, StaticSize(f.type));
                o.Bytes(reinterpret_cast<u8*>(&raw), 8);
            }
        }
    }
    return true;
}

bool HeapArchive::Restore(Vm& vm, VmThread& t, std::span<const u8> bytes, std::string& why) {
    // Runs no Java code: the library asks for the archive from static initializers, which must not see a class
    // initialize halfway. Allocation may collect, so objects live in m_objects, which the collector updates.
    auto fail = [&](std::string reason) {
        why = std::move(reason);
        m_objects.clear();
        return false;
    };
    Reader r{bytes};
    if (r.U32() != Magic)
        return fail("not a heap archive");
    std::vector<RClass*> classes(r.U32());
    for (RClass*& c : classes) {
        std::string_view key = r.Str();
        u32 size = r.U32();
        c = r.ok ? ClassFromKey(vm, key) : nullptr;
        if (!c || (size && c->instanceSize != size))
            return fail(std::format("class {} {}", key, c ? "changed layout" : "is missing"));
    }
    u32 count = r.U32();
    if (!r.ok || count > bytes.size())
        return fail("corrupt heap archive");
    struct Pending {
        u8 kind;
        RClass* c;
        u32 hash;
        std::span<const u8> data;
        u32 length;
        std::string_view name;
    };
    std::vector<Pending> pending(count);
    for (u32 i = 0; i < count && r.ok; ++i) {
        Pending& p = pending[i];
        p.kind = r.U8();
        u32 ci = r.U32();
        if (ci >= classes.size())
            return fail("corrupt heap archive");
        p.c = classes[ci];
        switch (p.kind) {
        case Mirror:
            p.hash = r.U32();
            break;
        case StaticConstant:
            p.name = r.Str();
            break;
        case ArrayObject:
            p.hash = r.U32();
            p.length = r.U32();
            p.data = r.Bytes(p.c->component->isPrimitive ? usize(p.length) << p.c->elemShift : usize(p.length) * 4);
            break;
        case Plain:
            p.hash = r.U32();
            p.data = r.Bytes(p.c->instanceSize - ObjectHeaderSize);
            break;
        default:
            r.ok = false;
        }
    }
    if (!r.ok)
        return fail("corrupt heap archive");
    m_objects.assign(count, nullptr);
    for (u32 i = 0; i < count; ++i) {
        Pending& p = pending[i];
        Object* o = nullptr;
        switch (p.kind) {
        case Mirror:
            o = vm.Mirror(t, p.c);
            if (o && p.hash && !(o->flags & LockWordMask))
                o->flags |= p.hash << HashShift;
            break;
        case StaticConstant: {
            JField* f = p.c->init == InitState::Initialized ? vm.FindField(p.c->jc, p.name) : nullptr;
            o = f ? *reinterpret_cast<Object**>(vm.StaticAddress(f)) : nullptr;
            if (!o)
                return fail(std::format("{}.{} is not available yet", p.c->Name(), p.name));
            break;
        }
        case ArrayObject:
            o = vm.NewArray(t, p.c, i32(p.length));
            if (o && p.hash)
                o->flags |= p.hash << HashShift;
            break;
        default:
            o = vm.New(t, p.c);
            if (o && p.hash)
                o->flags |= p.hash << HashShift;
        }
        if (!o)
            return fail("out of memory");
        m_objects[i] = o;
    }
    // Contents. Nothing allocates from here on, so objects stay where they are.
    auto ref = [&](u64 v) { return v && v <= count ? m_objects[v - 1] : nullptr; };
    for (u32 i = 0; i < count; ++i) {
        Pending& p = pending[i];
        Object* o = m_objects[i];
        if (p.kind == ArrayObject) {
            auto* a = static_cast<Array*>(o);
            if (p.c->component->isPrimitive) {
                std::memcpy(a->Data(), p.data.data(), p.data.size());
                continue;
            }
            for (u32 k = 0; k < p.length; ++k) {
                u32 v;
                std::memcpy(&v, p.data.data() + usize(k) * 4, 4);
                a->Elements<Object*>()[k] = ref(v);
            }
        } else if (p.kind == Plain) {
            std::memcpy(reinterpret_cast<u8*>(o) + ObjectHeaderSize, p.data.data(), p.data.size());
            for (u32 off : p.c->refOffsets)
                o->At<Object*>(off) = ref(o->At<u64>(off));
        }
    }
    // Objects whose identity the runtime already decided: strings it interned and constants of enum classes it
    // initialized. References to the archived copies move to the runtime's.
    std::unordered_map<Object*, Object*> replaced;
    for (u32 n = r.U32(); n-- && r.ok;) {
        u32 i = r.U32();
        if (i >= count)
            return fail("corrupt heap archive");
        if (Object* canonical = vm.Intern(t, m_objects[i]); canonical != m_objects[i])
            replaced.emplace(m_objects[i], canonical);
    }
    auto classList = [&](std::vector<RClass*>& out) {
        for (u32 k = r.U32(); k-- && r.ok;) {
            u32 ci = r.U32();
            if (ci >= classes.size())
                return false;
            out.push_back(classes[ci]);
        }
        return r.ok;
    };
    std::vector<Root> roots;
    for (u32 n = r.U32(); n-- && r.ok;) {
        std::string_view owner = r.Str(), field = r.Str();
        u32 i = r.U32();
        RClass* c = vm.Class(owner);
        JField* f = c ? vm.FindField(c->jc, field) : nullptr;
        if (!f || i >= count)
            return fail(std::format("no field {}.{}", owner, field));
        roots.push_back({c, f, i, {}});
        if (!classList(roots.back().classes))
            return fail("corrupt heap archive");
    }
    std::vector<std::pair<std::string, u32>> packages;
    for (u32 n = r.U32(); n-- && r.ok;) {
        std::string pkg(r.Str());
        u32 i = r.U32();
        if (i >= count)
            return fail("corrupt heap archive");
        packages.emplace_back(std::move(pkg), i);
    }
    std::vector<RClass*> moduleClasses;
    if (!classList(moduleClasses))
        return fail("corrupt heap archive");
    RClass* enumClass = vm.Class("java/lang/Enum");
    u32 enumNameOff = vm.FieldOffset(vm.FindField(enumClass->jc, "name"));
    struct EnumStatics {
        RClass* c;
        std::vector<std::pair<JField*, u64>> values;
    };
    std::vector<EnumStatics> preinit;
    for (u32 n = r.U32(); n-- && r.ok;) {
        u32 ci = r.U32();
        if (ci >= classes.size())
            return fail("corrupt heap archive");
        RClass* e = classes[ci];
        EnumStatics st{e, {}};
        for (u32 k = r.U32(); k-- && r.ok;) {
            std::string_view name = r.Str();
            JField* f = vm.FindField(e->jc, name);
            if (!f)
                return fail(std::format("no field {}.{}", e->Name(), name));
            if (f->type == BasicType::Object || f->type == BasicType::Array) {
                st.values.emplace_back(f, r.U32());
            } else {
                u64 raw;
                std::memcpy(&raw, r.Bytes(8).data(), 8);
                st.values.emplace_back(f, raw);
            }
        }
        if (e->init == InitState::Initialized) {
            for (u32 i = 0; i < count; ++i)
                if (pending[i].kind == Plain && EnumClassOf(pending[i].c) == e) {
                    std::string name = vm.StringUtf8(m_objects[i]->At<Object*>(enumNameOff));
                    JField* f = vm.FindField(e->jc, name);
                    Object* live = f ? *reinterpret_cast<Object**>(vm.StaticAddress(f)) : nullptr;
                    if (!live)
                        return fail(std::format("no constant {}.{}", e->Name(), name));
                    replaced.emplace(m_objects[i], live);
                }
        } else if (e->init == InitState::Linked && enumClass->init == InitState::Initialized) {
            preinit.push_back(std::move(st));
        } else {
            return fail(std::format("{} is {}", e->Name(),
                                    enumClass->init != InitState::Initialized ? "ahead of java.lang.Enum" : "initializing"));
        }
    }
    if (!r.ok)
        return fail("corrupt heap archive");
    if (!replaced.empty()) {
        auto patch = [&](Object*& slot) {
            if (auto it = replaced.find(slot); it != replaced.end())
                slot = it->second;
        };
        for (u32 i = 0; i < count; ++i) {
            Object* o = m_objects[i];
            if (pending[i].kind == ArrayObject && !pending[i].c->component->isPrimitive)
                for (i32 k = 0; k < static_cast<Array*>(o)->length; ++k)
                    patch(static_cast<Array*>(o)->Elements<Object*>()[k]);
            else if (pending[i].kind == Plain)
                for (u32 off : pending[i].c->refOffsets)
                    patch(o->At<Object*>(off));
        }
        for (Object*& o : m_objects)
            patch(o);
    }
    for (EnumStatics& st : preinit) {
        for (auto [f, v] : st.values) {
            u8* at = vm.StaticAddress(f);
            if (f->type == BasicType::Object || f->type == BasicType::Array)
                *reinterpret_cast<Object**>(at) = ref(v);
            else
                std::memcpy(at, &v, StaticSize(f->type));
        }
        st.c->init = InitState::Initialized;
    }
    m_roots = std::move(roots);
    m_packages = std::move(packages);
    m_moduleClasses = std::move(moduleClasses);
    m_ready = true;
    return true;
}

bool HeapArchive::InitializeClasses(Vm& vm, VmThread& t, const std::vector<RClass*>& classes) {
    for (RClass* k : classes)
        if (k->init != InitState::Initialized && !vm.Initialize(t, k))
            return false;
    return true;
}

void HeapArchive::InitializeFrom(Vm& vm, VmThread& t, RClass* c) {
    for (const Root& root : m_roots)
        if (root.holder == c) {
            if (!InitializeClasses(vm, t, root.classes))
                return;
            *reinterpret_cast<Object**>(vm.StaticAddress(root.field)) = m_objects[root.object];
        }
}

void HeapArchive::DefineModules(Vm& vm, VmThread& t) {
    if (!InitializeClasses(vm, t, m_moduleClasses))
        return;
    std::vector<std::pair<std::string, Object*>> modules;
    for (auto& [pkg, i] : m_packages)
        modules.emplace_back(pkg, m_objects[i]);
    vm.Native().DefineArchivedModules(t, modules);
}

void HeapArchive::ForEachRoot(const std::function<void(Object*&)>& f) {
    for (Object*& o : m_objects)
        if (o)
            f(o);
}

} // namespace Rift::Runtime
