#include "Rift/Universe/Universe.h"

#include "Rift/Universe/IndyLowering.h"
#include "Rift/Support/BootTrace.h"

#include "Rift/ClassFile/ClassPath.h"

namespace Rift {

JField* JClass::DeclaredField(Symbol n, Symbol d) {
    for (JField& f : fields)
        if (f.name == n && f.desc == d)
            return &f;
    return nullptr;
}

JMethod* JClass::DeclaredMethod(Symbol n, Symbol d) {
    for (JMethod& m : methods)
        if (m.name == n && m.desc == d)
            return &m;
    return nullptr;
}

Universe::Universe(ClassPath& classPath, SymbolTable& symbols) : m_classPath(classPath), m_symbols(symbols) {
    m_names.javaLangObject = symbols.Intern("java/lang/Object");
    m_names.javaLangClass = symbols.Intern("java/lang/Class");
    m_names.javaLangString = symbols.Intern("java/lang/String");
    m_names.javaLangThrowable = symbols.Intern("java/lang/Throwable");
    m_names.javaLangCloneable = symbols.Intern("java/lang/Cloneable");
    m_names.javaIoSerializable = symbols.Intern("java/io/Serializable");
    m_names.javaLangInvokeMethodHandle = symbols.Intern("java/lang/invoke/MethodHandle");
    m_names.javaLangInvokeVarHandle = symbols.Intern("java/lang/invoke/VarHandle");
    m_names.init = symbols.Intern("<init>");
    m_names.clinit = symbols.Intern("<clinit>");

    static constexpr const char* primitiveNames[] = {"void", "boolean", "byte", "char", "short",
                                                     "int",  "long",    "float", "double"};
    for (u32 t = 0; t <= u32(BasicType::Double); ++t) {
        JClass* c = NewClass(symbols.Intern(primitiveNames[t]));
        c->access = AccPublic | AccFinal | AccAbstract;
        c->isPrimitive = true;
        c->elementType = BasicType(t);
        c->state = ClassState::Linked;
        m_primitives[t] = c;
    }
}

JClass* Universe::NewClass(Symbol name) {
    JClass* c = m_arena.New<JClass>();
    c->name = name;
    c->id = u32(m_classes.size());
    c->elementType = BasicType::Object;
    m_classes.push_back(c);
    m_byName.emplace(name.id, c);
    return c;
}

JClass* Universe::Lookup(std::string_view name) { return Lookup(m_symbols.Intern(name)); }

JClass* Universe::Loaded(std::string_view name) {
    auto it = m_byName.find(m_symbols.Intern(name).id);
    return it != m_byName.end() && it->second->state == ClassState::Linked ? it->second : nullptr;
}

JClass* Universe::Lookup(Symbol name) {
    if (auto it = m_byName.find(name.id); it != m_byName.end()) {
        JClass* c = it->second;
        if (c->state == ClassState::Loading) {
            Error("class circularity: " + std::string(m_symbols.Str(name)));
            return nullptr;
        }
        return c->state == ClassState::Linked ? c : nullptr;
    }
    std::string_view s = m_symbols.Str(name);
    if (!s.empty() && s[0] == '[')
        return FromDescriptor(s);
    if (!m_defining)
        if (JClass* c = SpinCallSiteClass(s))
            return c;
    return Load(name);
}

// Classes spun for an invokedynamic site are named Caller$$Lambda$<constant index> (or $$Indy$), so a name alone
// is enough to spin the class again, as compiled code from an image does.
JClass* Universe::SpinCallSiteClass(std::string_view name) {
    usize at = name.find("$$Lambda$");
    usize skip = 9;
    if (at == std::string_view::npos) {
        at = name.find("$$Indy$");
        skip = 7;
    }
    if (at == std::string_view::npos || at + skip >= name.size())
        return nullptr;
    u32 index = 0;
    for (char ch : name.substr(at + skip)) {
        if (ch < '0' || ch > '9' || index > 0xffff)
            return nullptr;
        index = index * 10 + u32(ch - '0');
    }
    if (index == 0 || index > 0xffff)
        return nullptr;
    JClass* caller = Lookup(name.substr(0, at));
    if (!caller || !caller->file)
        return nullptr;
    std::string error;
    JMethod* m = InvokeDynamicTarget(caller, u16(index), error);
    return m && m_symbols.Str(m->owner->name) == name ? m->owner : nullptr;
}

JClass* Universe::FindLoaded(Symbol name) const {
    auto it = m_byName.find(name.id);
    return it != m_byName.end() && it->second->state == ClassState::Linked ? it->second : nullptr;
}

JClass* Universe::FindLoadedDescriptor(std::string_view desc) const {
    if (desc.size() > 2 && desc[0] == 'L') {
        Symbol s = m_symbols.Find(desc.substr(1, desc.size() - 2));
        return s ? FindLoaded(s) : nullptr;
    }
    if (!desc.empty() && desc[0] == '[') {
        Symbol s = m_symbols.Find(desc);
        return s ? FindLoaded(s) : nullptr;
    }
    return nullptr;
}

JClass* Universe::FromDescriptor(std::string_view desc) {
    if (desc == "V")
        return Primitive(BasicType::Void);
    TypeDesc t;
    if (!ParseFieldDescriptor(desc, t))
        return nullptr;
    if (t.type != BasicType::Array) {
        if (t.type == BasicType::Object)
            return Lookup(desc.substr(1, desc.size() - 2));
        return Primitive(t.type);
    }
    JClass* c = FromDescriptor(desc.substr(1));
    return c ? ArrayOf(c) : nullptr;
}

JClass* Universe::ArrayOf(JClass* component) {
    if (component->arrayOf)
        return component->arrayOf;
    std::string name = "[";
    if (component->isPrimitive)
        name += BasicTypeChar(component->elementType);
    else if (component->IsArray())
        name += m_symbols.Str(component->name);
    else
        name.append("L").append(m_symbols.Str(component->name)).append(";");
    JClass* a = NewClass(m_symbols.Intern(name));
    a->access = AccPublic | AccFinal | AccAbstract;
    a->component = component;
    a->dimensions = u8(component->dimensions + 1);
    a->elementType = component->IsArray() ? component->elementType
                     : component->isPrimitive ? component->elementType
                                              : BasicType::Object;
    a->super = Lookup(m_names.javaLangObject);
    a->depth = 1;
    JClass* cloneable = Lookup(m_names.javaLangCloneable);
    JClass* serializable = Lookup(m_names.javaIoSerializable);
    auto ifaces = m_arena.NewArray<JClass*>(2);
    u32 n = 0;
    if (cloneable)
        ifaces[n++] = cloneable;
    if (serializable)
        ifaces[n++] = serializable;
    a->interfaces = {ifaces, n};
    a->state = ClassState::Linked;
    component->arrayOf = a;
    return a;
}

JClass* Universe::DefineClass(std::vector<u8> bytes, std::string& error, bool library) {
    const ClassFile* cf = m_classPath.Define(std::move(bytes), error, library);
    if (!cf)
        return nullptr;
    usize errors = m_errors.size();
    // A name looked up before and not found is defined now.
    if (auto it = m_byName.find(cf->name.id); it != m_byName.end() && it->second->state == ClassState::Error) {
        JClass* failed = it->second;
        failed->state = ClassState::Loading;
        failed->state = Link(failed, cf) ? ClassState::Linked : ClassState::Error;
    }
    bool defining = m_defining;
    m_defining = true;
    JClass* c = Lookup(cf->name);
    m_defining = defining;
    if (!c && m_errors.size() > errors)
        error = m_errors.back();
    if (c)
        m_synthetic.push_back(c);
    return c;
}

bool Universe::NeedsInitialization(JClass* c) {
    if (!c || c->IsArray() || c->isPrimitive)
        return false;
    if (m_needsInit.size() <= c->id)
        m_needsInit.resize(usize(c->id) + 1, -1);
    if (m_needsInit[c->id] >= 0)
        return m_needsInit[c->id];
    bool needs = c->file && c->file->FindMethod(m_names.clinit, m_symbols.Intern("()V"));
    if (!needs && c->super)
        needs = NeedsInitialization(c->super);
    for (usize i = 0; !needs && i < c->interfaces.size(); ++i)
        needs = NeedsInitialization(c->interfaces[i]);
    m_needsInit[c->id] = needs;
    return needs;
}

JMethod* Universe::InvokeDynamicTarget(JClass* caller, u16 cpIndex, std::string& error) {
    u64 key = u64(caller->id) << 16 | cpIndex;
    if (auto it = m_indySites.find(key); it != m_indySites.end())
        return it->second;
    JMethod* m = LowerInvokeDynamic(*this, caller, cpIndex, error);
    if (m)
        m_indySites.emplace(key, m);
    return m;
}

JClass* Universe::Load(Symbol name) {
    BootTimer timer;
    const ClassFile* cf = m_classPath.Load(name);
    JClass* c = NewClass(name);
    if (!cf) {
        c->state = ClassState::Error;
        const std::string& why = m_classPath.LastError();
        if (!why.empty() && why.starts_with(m_symbols.Str(name)))
            Error(why);
        else
            Error("class not found: " + std::string(m_symbols.Str(name)));
        return nullptr;
    }
    c->state = ClassState::Loading;
    if (!Link(c, cf)) {
        c->state = ClassState::Error;
        return nullptr;
    }
    c->state = ClassState::Linked;
    if (name == m_names.javaLangObject)
        m_object = c;
    return c;
}

bool Universe::Link(JClass* c, const ClassFile* cf) {
    c->file = cf;
    c->access = cf->access;
    std::string_view name = m_symbols.Str(c->name);
    if (cf->super) {
        c->super = Lookup(cf->super);
        if (!c->super) {
            Error("cannot link " + std::string(name) + ": missing superclass " + std::string(m_symbols.Str(cf->super)));
            return false;
        }
        if (c->super->IsInterface() || (c->super->access & AccFinal)) {
            Error("cannot link " + std::string(name) + ": invalid superclass");
            return false;
        }
        c->depth = c->super->depth + 1;
    } else if (c->name != m_names.javaLangObject) {
        Error("cannot link " + std::string(name) + ": no superclass");
        return false;
    }
    auto ifaces = m_arena.NewArray<JClass*>(cf->interfaces.size());
    for (usize i = 0; i < cf->interfaces.size(); ++i) {
        ifaces[i] = Lookup(cf->interfaces[i]);
        if (!ifaces[i] || !ifaces[i]->IsInterface()) {
            Error("cannot link " + std::string(name) + ": bad interface " +
                  std::string(m_symbols.Str(cf->interfaces[i])));
            return false;
        }
    }
    c->interfaces = {ifaces, cf->interfaces.size()};

    auto fields = m_arena.NewArray<JField>(cf->fields.size());
    for (usize i = 0; i < cf->fields.size(); ++i) {
        const FieldInfo& fi = cf->fields[i];
        JField& f = fields[i];
        f.owner = c;
        f.name = fi.name;
        f.desc = fi.desc;
        f.access = fi.access;
        f.info = &fi;
        f.id = m_fieldCount++;
        TypeDesc t;
        if (!ParseFieldDescriptor(m_symbols.Str(fi.desc), t)) {
            Error("bad field descriptor in " + std::string(name));
            return false;
        }
        f.type = t.type;
    }
    c->fields = {fields, cf->fields.size()};

    bool isMethodHandle = c->name == m_names.javaLangInvokeMethodHandle || c->name == m_names.javaLangInvokeVarHandle;
    auto methods = m_arena.NewArray<JMethod>(cf->methods.size());
    for (usize i = 0; i < cf->methods.size(); ++i) {
        const MethodInfo& mi = cf->methods[i];
        JMethod& m = methods[i];
        m.owner = c;
        m.name = mi.name;
        m.desc = mi.desc;
        m.access = mi.access;
        m.info = &mi;
        m.id = m_methodCount++;
        std::string_view desc = m_symbols.Str(mi.desc);
        MethodDescIterator it(desc);
        TypeDesc t;
        u32 slots = (mi.access & AccStatic) ? 0 : 1;
        while (it.Next(t))
            slots += SlotCount(t.type);
        if (!it.Valid() || slots > 255) {
            Error("bad method descriptor in " + std::string(name));
            return false;
        }
        m.argSlots = u16(slots);
        m.returnType = it.Return().type;
        m.signaturePolymorphic = isMethodHandle && (mi.access & AccNative) && (mi.access & AccVarargs) &&
                                 desc.starts_with("([Ljava/lang/Object;)");
    }
    c->methods = {methods, cf->methods.size()};
    return true;
}

bool Universe::IsSubclassOf(const JClass* sub, const JClass* super) const {
    if (sub->depth < super->depth)
        return false;
    while (sub && sub->depth > super->depth)
        sub = sub->super;
    return sub == super;
}

bool Universe::IsAssignable(const JClass* from, const JClass* to) const {
    if (from == to)
        return true;
    if (to->isPrimitive || from->isPrimitive)
        return false;
    if (to == m_object)
        return true;
    if (from->IsArray()) {
        if (to->IsArray()) {
            if (from->component->isPrimitive || to->component->isPrimitive)
                return from->component == to->component;
            return IsAssignable(from->component, to->component);
        }
        if (!to->IsInterface())
            return false;
    } else if (!to->IsInterface()) {
        return !from->IsInterface() && IsSubclassOf(from, to);
    }
    for (const JClass* c = from; c; c = c->super)
        for (JClass* i : c->interfaces)
            if (i == to || IsAssignable(i, to))
                return true;
    return false;
}

JField* Universe::ResolveField(JClass* c, Symbol name, Symbol desc) {
    for (JClass* k = c; k; k = k->super) {
        if (JField* f = k->DeclaredField(name, desc))
            return f;
        for (JClass* i : k->interfaces)
            if (JField* f = ResolveField(i, name, desc))
                return f;
    }
    return nullptr;
}

JMethod* Universe::MaximallySpecific(JClass* c, Symbol name, Symbol desc) {
    JMethod* best = nullptr;
    JMethod* fallback = nullptr;
    auto visit = [&](auto& self, JClass* k) -> void {
        for (JClass* i : k->interfaces) {
            if (JMethod* m = i->DeclaredMethod(name, desc); m && !m->IsPrivate() && !m->IsStatic()) {
                if (!m->IsAbstract()) {
                    if (!best || IsAssignable(m->owner, best->owner))
                        best = m;
                } else if (!fallback) {
                    fallback = m;
                }
            }
            self(self, i);
        }
    };
    for (JClass* k = c; k; k = k->super)
        visit(visit, k);
    return best ? best : fallback;
}

JMethod* Universe::ResolveMethod(JClass* c, Symbol name, Symbol desc) {
    if (c->IsInterface())
        return nullptr;
    for (JClass* k = c; k; k = k->super) {
        if (JMethod* m = k->DeclaredMethod(name, desc))
            return m;
        if (k->name == m_names.javaLangInvokeMethodHandle || k->name == m_names.javaLangInvokeVarHandle)
            for (JMethod& m : k->methods)
                if (m.name == name && m.signaturePolymorphic)
                    return &m;
    }
    return MaximallySpecific(c, name, desc);
}

JMethod* Universe::ResolveInterfaceMethod(JClass* c, Symbol name, Symbol desc) {
    if (!c->IsInterface())
        return nullptr;
    if (JMethod* m = c->DeclaredMethod(name, desc))
        return m;
    if (m_object)
        if (JMethod* m = m_object->DeclaredMethod(name, desc); m && (m->access & AccPublic) && !m->IsStatic())
            return m;
    return MaximallySpecific(c, name, desc);
}

bool Universe::SamePackage(const JClass* a, const JClass* b) const {
    std::string_view x = m_symbols.Str(a->name), y = m_symbols.Str(b->name);
    usize i = x.rfind('/'), j = y.rfind('/');
    std::string_view px = i == std::string_view::npos ? std::string_view{} : x.substr(0, i);
    std::string_view py = j == std::string_view::npos ? std::string_view{} : y.substr(0, j);
    return px == py;
}

bool Universe::Overrides(const JMethod* m, const JMethod* base) const {
    if (m == base)
        return true;
    if (m->IsStatic() || m->IsPrivate() || base->IsPrivate() || m->name != base->name || m->desc != base->desc)
        return false;
    if (base->access & (AccPublic | AccProtected))
        return true;
    if (SamePackage(m->owner, base->owner))
        return true;
    for (const JClass* k = m->owner->super; k && k != base->owner; k = k->super)
        for (const JMethod& mid : k->methods)
            if (mid.name == m->name && mid.desc == m->desc && !mid.IsStatic() && !mid.IsPrivate() &&
                ((mid.access & (AccPublic | AccProtected)) || SamePackage(m->owner, k)) && Overrides(&mid, base))
                return true;
    return false;
}

JMethod* Universe::LookupVirtual(JClass* receiver, const JMethod* resolved) {
    if (resolved->IsPrivate())
        return const_cast<JMethod*>(resolved);
    for (JClass* k = receiver; k; k = k->super) {
        JMethod* m = k->DeclaredMethod(resolved->name, resolved->desc);
        if (m && Overrides(m, resolved))
            return m;
    }
    return MaximallySpecific(receiver, resolved->name, resolved->desc);
}

} // namespace Rift
