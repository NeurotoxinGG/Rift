#include "Rift/Lib/Natives/Support.h"

namespace Rift::Runtime {

namespace {

Vm& VM(VmThread& t) { return *t.vm; }
RClass* Of(VmThread& t, Object* mirror) { return VM(t).FromMirror(mirror); }
Object* MirrorOf(VmThread& t, JClass* c) { return c ? VM(t).Mirror(t, VM(t).Class(c)) : nullptr; }

std::string Dotted(std::string_view s) {
    std::string r(s);
    std::replace(r.begin(), r.end(), '/', '.');
    // A hidden class: its number follows a slash.
    if (usize h = r.rfind("+0x"); h != std::string::npos && r.find_first_of("./", h) == std::string::npos)
        r[h] = '/';
    return r;
}

u64 IsHidden(VmThread& t, const u64* a) {
    RClass* c = VM(t).FromMirror(ArgRef(a, 0));
    if (!c || c->isPrimitive || c->isArray)
        return 0;
    std::string_view n = c->Name();
    usize h = n.rfind("+0x");
    return h != std::string_view::npos && n.find('/', h) == std::string_view::npos;
}

JClass* ClassFromDesc(VmThread& t, std::string_view desc) { return VM(t).U().FromDescriptor(desc); }

Array* ByteArray(VmThread& t, Blob b) {
    if (b.empty())
        return nullptr;
    Array* a = VM(t).NewArray(t, VM(t).wk.byteArray, i32(b.size()));
    if (a)
        std::memcpy(a->Data(), b.data(), b.size());
    return a;
}

Array* ClassArray(VmThread& t, const std::vector<JClass*>& classes) {
    Vm& vm = VM(t);
    RootScope roots(t);
    auto* a = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(vm.wk.klass), i32(classes.size()))));
    for (usize i = 0; a && i < classes.size(); ++i)
        a->Elements<Object*>()[i] = MirrorOf(t, classes[i]);
    return a;
}

std::vector<JClass*> ParamClasses(VmThread& t, std::string_view desc, JClass** ret = nullptr) {
    std::vector<JClass*> out;
    MethodDescIterator it(desc);
    TypeDesc td;
    while (it.Next(td))
        out.push_back(ClassFromDesc(t, td.text));
    if (ret)
        *ret = ClassFromDesc(t, it.Return().text);
    return out;
}

std::vector<JClass*> Exceptions(VmThread& t, JMethod* m) {
    std::vector<JClass*> out;
    if (m->info)
        for (Symbol s : m->info->Extras().exceptions)
            if (JClass* c = VM(t).U().Lookup(s))
                out.push_back(c);
    return out;
}

Object* SignatureString(VmThread& t, Symbol s) { return s.id ? Str(t, VM(t).Sym().Str(s)) : nullptr; }

u64 Noop(VmThread&, const u64*) { return 0; }
u64 False(VmThread&, const u64*) { return 0; }
u64 Null(VmThread&, const u64*) { return 0; }

// java.lang.Class

u64 IsInstance(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    Object* o = ArgRef(a, 1);
    return o && !c->isPrimitive && VM(t).IsAssignable(o->klass, c);
}

u64 IsAssignableFrom(VmThread& t, const u64* a) {
    RClass* to = Of(t, ArgRef(a, 0));
    RClass* from = Of(t, ArgRef(a, 1));
    if (!from)
        return Throw(t, "java/lang/NullPointerException");
    if (to->isPrimitive || from->isPrimitive)
        return to == from;
    return VM(t).IsAssignable(from, to);
}

u64 InitClassName(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    std::string name;
    if (c->isPrimitive) {
        static const char* names[] = {"void", "boolean", "byte", "char", "short", "int", "long", "float", "double"};
        name = names[u32(c->jc->elementType)];
    } else {
        name = Dotted(c->Name());
    }
    Object* s = VM(t).Intern(t, Str(t, name));
    ArgRef(a, 0)->At<Object*>(Off(t, "java/lang/Class", "name")) = s;
    return Ret(s);
}

u64 GetSuperclass(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    if (c->isPrimitive || c->jc->IsInterface() || !c->super)
        return 0;
    return Ret(VM(t).Mirror(t, c->super));
}

u64 GetInterfaces0(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    std::vector<JClass*> list;
    if (c->isArray)
        list = {VM(t).U().Lookup("java/lang/Cloneable"), VM(t).U().Lookup("java/io/Serializable")};
    else if (!c->isPrimitive)
        list.assign(c->jc->interfaces.begin(), c->jc->interfaces.end());
    return Ret(ClassArray(t, list));
}

const InnerClass* SelfInner(RClass* c) {
    if (!c->jc->file)
        return nullptr;
    for (const InnerClass& ic : c->jc->file->innerClasses)
        if (ic.inner == c->jc->name)
            return &ic;
    return nullptr;
}

u64 GetDeclaringClass0(VmThread& t, const u64* a) {
    const InnerClass* ic = SelfInner(Of(t, ArgRef(a, 0)));
    if (!ic || !ic->outer.id)
        return 0;
    return Ret(MirrorOf(t, VM(t).U().Lookup(ic->outer)));
}

u64 GetSimpleBinaryName0(VmThread& t, const u64* a) {
    const InnerClass* ic = SelfInner(Of(t, ArgRef(a, 0)));
    if (!ic || !ic->name.id)
        return 0;
    return Ret(Str(t, VM(t).Sym().Str(ic->name)));
}

u64 GetEnclosingMethod0(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    const ClassFile* f = c->jc->file;
    if (!f || !f->enclosingClass.id)
        return 0;
    Vm& vm = VM(t);
    RootScope roots(t);
    auto* arr = static_cast<Array*>(roots(vm.NewArray(t, vm.wk.objectArray, 3)));
    arr->Elements<Object*>()[0] = MirrorOf(t, vm.U().Lookup(f->enclosingClass));
    if (f->enclosingMethodName.id) {
        arr->Elements<Object*>()[1] = Str(t, vm.Sym().Str(f->enclosingMethodName));
        arr->Elements<Object*>()[2] = Str(t, vm.Sym().Str(f->enclosingMethodDesc));
    }
    return Ret(arr);
}

u64 GetPrimitiveClass(VmThread& t, const u64* a) {
    std::string n = Utf8(t, ArgRef(a, 0));
    static const std::pair<const char*, BasicType> map[] = {
        {"void", BasicType::Void}, {"boolean", BasicType::Boolean}, {"byte", BasicType::Byte},
        {"char", BasicType::Char}, {"short", BasicType::Short},     {"int", BasicType::Int},
        {"long", BasicType::Long}, {"float", BasicType::Float},     {"double", BasicType::Double}};
    for (auto& [name, bt] : map)
        if (n == name)
            return Ret(VM(t).Mirror(t, VM(t).PrimitiveClass(bt)));
    return Throw(t, "java/lang/ClassNotFoundException", n);
}

u64 GetGenericSignature0(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    return c->jc->file ? Ret(SignatureString(t, c->jc->file->signature)) : 0;
}

u64 GetRawAnnotations(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    return c->jc->file ? Ret(ByteArray(t, c->jc->file->annotations)) : 0;
}

u64 GetRawTypeAnnotations(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    return c->jc->file ? Ret(ByteArray(t, c->jc->file->typeAnnotations)) : 0;
}

u64 GetConstantPool(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    RClass* cp = vm.Class("jdk/internal/reflect/ConstantPool");
    if (!vm.Initialize(t, cp))
        return 0;
    Object* o = vm.New(t, cp);
    if (o)
        o->At<RClass*>(vm.PoolSlot()) = Of(t, ArgRef(a, 0));
    return Ret(o);
}

i32 FieldModifiers(JField& f) { return f.access & 0x50df; }
i32 MethodModifiers(JMethod& m) { return m.access & 0x1dff; }

u64 GetDeclaredFields0(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    RClass* c = Of(t, ArgRef(a, 0));
    bool publicOnly = a[1] & 1;
    RClass* fieldClass = vm.Class("java/lang/reflect/Field");
    JMethod* init = vm.Method("java/lang/reflect/Field", "<init>",
                              "(Ljava/lang/Class;Ljava/lang/String;Ljava/lang/Class;IZILjava/lang/String;[B)V");
    std::vector<u32> slots;
    if (!c->isArray && !c->isPrimitive)
        for (u32 i = 0; i < c->jc->fields.size(); ++i)
            if (!publicOnly || (c->jc->fields[i].access & AccPublic))
                slots.push_back(i);
    RootScope roots(t);
    auto* arr = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(fieldClass), i32(slots.size()))));
    if (!arr)
        return 0;
    bool record = c->jc->file && c->jc->file->isRecord;
    for (usize i = 0; i < slots.size(); ++i) {
        JField& f = c->jc->fields[slots[i]];
        RootScope inner(t);
        Object* o = inner(vm.New(t, fieldClass));
        Object* name = inner(vm.Intern(t, Str(t, vm.Sym().Str(f.name))));
        Object* type = inner(MirrorOf(t, ClassFromDesc(t, vm.Sym().Str(f.desc))));
        Object* sig = inner(f.info ? SignatureString(t, f.info->signature) : nullptr);
        Object* ann = inner(f.info ? ByteArray(t, f.info->annotations) : nullptr);
        bool trusted = f.IsFinal() && (f.IsStatic() || record);
        u64 args[] = {Ret(o),        a[0],     Ret(name), Ret(type), u64(i64(FieldModifiers(f))), u64(trusted),
                      u64(slots[i]), Ret(sig), Ret(ann)};
        vm.Call(t, init, args, 9);
        if (t.exception)
            return 0;
        arr->Elements<Object*>()[i] = o;
    }
    return Ret(arr);
}

Object* NewMethodObject(VmThread& t, u64 mirror, RClass* c, u32 slot);

u64 GetDeclaredMethods0(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    RClass* c = Of(t, ArgRef(a, 0));
    bool publicOnly = a[1] & 1;
    RClass* methodClass = vm.Class("java/lang/reflect/Method");
    std::vector<u32> slots;
    if (!c->isArray && !c->isPrimitive)
        for (u32 i = 0; i < c->jc->methods.size(); ++i) {
            JMethod& m = c->jc->methods[i];
            std::string_view n = vm.Sym().Str(m.name);
            if (n == "<init>" || n == "<clinit>")
                continue;
            if (!publicOnly || (m.access & AccPublic))
                slots.push_back(i);
        }
    RootScope roots(t);
    auto* arr = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(methodClass), i32(slots.size()))));
    if (!arr)
        return 0;
    for (usize i = 0; i < slots.size(); ++i) {
        Object* o = NewMethodObject(t, a[0], c, slots[i]);
        if (!o)
            return 0;
        arr->Elements<Object*>()[i] = o;
    }
    return Ret(arr);
}

// A java.lang.reflect.Method for the method at slot of c, whose mirror is mirror.
Object* NewMethodObject(VmThread& t, u64 mirror, RClass* c, u32 slot) {
    Vm& vm = VM(t);
    RClass* methodClass = vm.Class("java/lang/reflect/Method");
    JMethod* init = vm.Method("java/lang/reflect/Method", "<init>",
                              "(Ljava/lang/Class;Ljava/lang/String;[Ljava/lang/Class;Ljava/lang/Class;"
                              "[Ljava/lang/Class;IILjava/lang/String;[B[B[B)V");
    {
        JMethod& m = c->jc->methods[slot];
        RootScope inner(t);
        JClass* rt = nullptr;
        auto params = ParamClasses(t, vm.Sym().Str(m.desc), &rt);
        Object* o = inner(vm.New(t, methodClass));
        Object* name = inner(vm.Intern(t, Str(t, vm.Sym().Str(m.name))));
        Object* ptypes = inner(ClassArray(t, params));
        Object* rtype = inner(MirrorOf(t, rt));
        Object* exc = inner(ClassArray(t, Exceptions(t, &m)));
        Object* sig = inner(m.info ? SignatureString(t, m.info->signature) : nullptr);
        Object* ann = inner(m.info ? ByteArray(t, m.info->Extras().annotations) : nullptr);
        Object* pann = inner(m.info ? ByteArray(t, m.info->Extras().parameterAnnotations) : nullptr);
        Object* adef = inner(m.info ? ByteArray(t, m.info->Extras().annotationDefault) : nullptr);
        u64 args[] = {Ret(o),   mirror,        Ret(name), Ret(ptypes), Ret(rtype), Ret(exc),
                      u64(i64(MethodModifiers(m))), u64(slot), Ret(sig), Ret(ann), Ret(pann), Ret(adef)};
        vm.Call(t, init, args, 12);
        return t.exception ? nullptr : o;
    }
}

// ObjectStreamClass.hasStaticInitializer: whether the class declares a static initializer.
u64 HasStaticInitializer(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    if (c->isArray || c->isPrimitive)
        return 0;
    for (const JMethod& m : c->jc->methods)
        if (VM(t).Sym().Str(m.name) == "<clinit>")
            return 1;
    return 0;
}

u64 GetRecordComponents0(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    RClass* c = Of(t, ArgRef(a, 0));
    if (c->isArray || c->isPrimitive || !c->jc->file || !c->jc->file->isRecord)
        return 0;
    const auto& comps = c->jc->file->recordComponents;
    JClass* rcClass = vm.U().Lookup("java/lang/reflect/RecordComponent");
    RClass* rc = vm.Class(rcClass);
    auto off = [&](const char* name) { return vm.FieldOffset(vm.FindField(rcClass, name)); };
    RootScope roots(t);
    auto* arr = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(rc), i32(comps.size()))));
    if (!arr)
        return 0;
    for (usize i = 0; i < comps.size(); ++i) {
        const RecordComponent& r = comps[i];
        RootScope inner(t);
        Object* o = inner(vm.New(t, rc));
        if (!o)
            return 0;
        arr->Elements<Object*>()[i] = o;
        o->At<Object*>(off("clazz")) = ArgRef(a, 0);
        o->At<Object*>(off("name")) = inner(vm.Intern(t, Str(t, vm.Sym().Str(r.name))));
        o->At<Object*>(off("type")) = MirrorOf(t, ClassFromDesc(t, vm.Sym().Str(r.desc)));
        o->At<Object*>(off("signature")) = inner(SignatureString(t, r.signature));
        o->At<Object*>(off("annotations")) = inner(ByteArray(t, r.annotations));
        std::string accessorDesc = "()" + std::string(vm.Sym().Str(r.desc));
        for (u32 s = 0; s < c->jc->methods.size(); ++s) {
            JMethod& m = c->jc->methods[s];
            if (m.name == r.name && vm.Sym().Str(m.desc) == accessorDesc) {
                Object* method = NewMethodObject(t, a[0], c, s);
                if (!method)
                    return 0;
                o->At<Object*>(off("accessor")) = method;
                break;
            }
        }
    }
    return Ret(arr);
}

u64 GetDeclaredConstructors0(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    RClass* c = Of(t, ArgRef(a, 0));
    bool publicOnly = a[1] & 1;
    RClass* ctorClass = vm.Class("java/lang/reflect/Constructor");
    JMethod* init = vm.Method("java/lang/reflect/Constructor", "<init>",
                              "(Ljava/lang/Class;[Ljava/lang/Class;[Ljava/lang/Class;IILjava/lang/String;[B[B)V");
    std::vector<u32> slots;
    if (!c->isArray && !c->isPrimitive && !c->jc->IsInterface())
        for (u32 i = 0; i < c->jc->methods.size(); ++i) {
            JMethod& m = c->jc->methods[i];
            if (vm.Sym().Str(m.name) == "<init>" && (!publicOnly || (m.access & AccPublic)))
                slots.push_back(i);
        }
    RootScope roots(t);
    auto* arr = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(ctorClass), i32(slots.size()))));
    if (!arr)
        return 0;
    for (usize i = 0; i < slots.size(); ++i) {
        JMethod& m = c->jc->methods[slots[i]];
        RootScope inner(t);
        Object* o = inner(vm.New(t, ctorClass));
        Object* ptypes = inner(ClassArray(t, ParamClasses(t, vm.Sym().Str(m.desc))));
        Object* exc = inner(ClassArray(t, Exceptions(t, &m)));
        Object* sig = inner(m.info ? SignatureString(t, m.info->signature) : nullptr);
        Object* ann = inner(m.info ? ByteArray(t, m.info->Extras().annotations) : nullptr);
        Object* pann = inner(m.info ? ByteArray(t, m.info->Extras().parameterAnnotations) : nullptr);
        u64 args[] = {Ret(o),   a[0],     Ret(ptypes), Ret(exc), u64(i64(MethodModifiers(m))), u64(slots[i]),
                      Ret(sig), Ret(ann), Ret(pann)};
        vm.Call(t, init, args, 9);
        if (t.exception)
            return 0;
        arr->Elements<Object*>()[i] = o;
    }
    return Ret(arr);
}

u64 GetDeclaredClasses0(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    std::vector<JClass*> list;
    if (c->jc->file)
        for (const InnerClass& ic : c->jc->file->innerClasses)
            if (ic.outer == c->jc->name && ic.inner.id)
                if (JClass* k = VM(t).U().Lookup(ic.inner))
                    list.push_back(k);
    return Ret(ClassArray(t, list));
}

u64 IsRecord0(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    return c->jc->file && c->jc->file->isRecord;
}

u64 GetNestHost0(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    if (c->jc->file && c->jc->file->nestHost.id)
        if (JClass* h = VM(t).U().Lookup(c->jc->file->nestHost))
            return Ret(MirrorOf(t, h));
    return a[0];
}

u64 GetPermittedSubclasses0(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    if (!c->jc->file || c->jc->file->permittedSubclasses.empty())
        return 0;
    std::vector<JClass*> list;
    for (Symbol s : c->jc->file->permittedSubclasses)
        if (JClass* k = VM(t).U().Lookup(s))
            list.push_back(k);
    return Ret(ClassArray(t, list));
}

u64 GetClassFileVersion0(VmThread& t, const u64* a) {
    const ClassFile* f = Of(t, ArgRef(a, 0))->jc->file;
    return f ? RetInt(i32(u32(f->minor) << 16 | f->major)) : RetInt(52);
}

u64 GetClassAccessFlagsRaw0(VmThread& t, const u64* a) { return RetInt(Of(t, ArgRef(a, 0))->jc->access); }

u64 ForName0(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    Object* nameObj = ArgRef(a, 0);
    if (!nameObj)
        return Throw(t, "java/lang/NullPointerException");
    std::string name = Utf8(t, nameObj);
    std::string internal = name;
    std::replace(internal.begin(), internal.end(), '.', '/');
    JClass* c = nullptr;
    if (name.find('/') == std::string::npos && !internal.empty())
        c = internal[0] == '[' ? vm.U().FromDescriptor(internal) : vm.U().Lookup(internal);
    RClass* rc = c && !c->isPrimitive ? vm.Class(c) : nullptr;
    // A class the image does not hold may still come from a class loader, which also throws the exception from its
    // own code as on HotSpot. Arrays are made by the VM.
    Object* loader = ArgRef(a, 2);
    if (!rc && loader && !internal.empty() && internal[0] != '[' && name.find('/') == std::string::npos) {
        RootScope roots(t);
        roots(loader);
        JMethod* loadClass = vm.Dispatch(
            loader->klass, vm.Method("java/lang/ClassLoader", "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;"));
        Object* mirror = loadClass ? reinterpret_cast<Object*>(vm.Call(t, loadClass, {Ret(loader), Ret(nameObj)})) : nullptr;
        if (t.exception)
            return 0;
        rc = mirror ? vm.FromMirror(mirror) : nullptr;
        if (!rc)
            return Throw(t, "java/lang/ClassNotFoundException", name);
    }
    if (!rc)
        return Throw(t, "java/lang/ClassNotFoundException", name);
    if ((a[1] & 1) && !vm.Initialize(t, rc))
        return 0;
    return Ret(vm.Mirror(t, rc));
}

// jdk.internal.reflect.ConstantPool

const ConstantPool& PoolOf(VmThread& t, const u64* a) {
    static const ConstantPool empty{};
    RClass* c = ArgRef(a, 0)->At<RClass*>(VM(t).PoolSlot());
    return c && c->jc && c->jc->file ? c->jc->file->pool : empty;
}

u64 CpGetSize(VmThread& t, const u64* a) { return RetInt(PoolOf(t, a).Count()); }
u64 CpGetUtf8At(VmThread& t, const u64* a) {
    const ConstantPool& p = PoolOf(t, a);
    if (!p.Is(u16(a[1]), CpTag::Utf8))
        return Throw(t, "java/lang/IllegalArgumentException", "Wrong type at constant pool index");
    return Ret(Str(t, VM(t).Sym().Str(p.Utf8(u16(a[1])))));
}
u64 CpGetIntAt(VmThread& t, const u64* a) { return RetInt(PoolOf(t, a).Int(u16(a[1]))); }
u64 CpGetLongAt(VmThread& t, const u64* a) { return RetLong(PoolOf(t, a).Long(u16(a[1]))); }
u64 CpGetFloatAt(VmThread& t, const u64* a) { return u64(std::bit_cast<u32>(PoolOf(t, a).Float(u16(a[1])))); }
u64 CpGetDoubleAt(VmThread& t, const u64* a) { return std::bit_cast<u64>(PoolOf(t, a).Double(u16(a[1]))); }
u64 CpGetStringAt(VmThread& t, const u64* a) {
    return Ret(VM(t).Intern(t, Str(t, VM(t).Sym().Str(PoolOf(t, a).String(u16(a[1]))))));
}
u64 CpGetClassAt(VmThread& t, const u64* a) {
    Symbol name = PoolOf(t, a).ClassName(u16(a[1]));
    std::string_view n = VM(t).Sym().Str(name);
    RClass* c = n.starts_with('[') ? VM(t).Class(n) : nullptr;
    if (!c)
        if (JClass* jc = VM(t).U().Lookup(name))
            c = VM(t).Class(jc);
    return c ? Ret(VM(t).Mirror(t, c)) : Throw(t, "java/lang/NoClassDefFoundError", std::string(n));
}
u64 CpGetTagAt(VmThread& t, const u64* a) { return RetInt(i32(PoolOf(t, a).Tag(u16(a[1])))); }
u64 CpGetClassRefIndexAt(VmThread& t, const u64* a) { return RetInt(PoolOf(t, a).Lo(u16(a[1]))); }
u64 CpGetNameAndTypeRefIndexAt(VmThread& t, const u64* a) { return RetInt(PoolOf(t, a).Hi(u16(a[1]))); }
u64 CpGetMemberRefInfoAt(VmThread& t, const u64* a) {
    MemberRef ref;
    if (!PoolOf(t, a).Member(u16(a[1]), ref))
        return Throw(t, "java/lang/IllegalArgumentException", "Wrong type at constant pool index");
    auto& sym = VM(t).Sym();
    return Ret(StringArray(t, {std::string(sym.Str(ref.owner)), std::string(sym.Str(ref.name)),
                               std::string(sym.Str(ref.desc))}));
}
u64 CpGetNameAndTypeRefInfoAt(VmThread& t, const u64* a) {
    Symbol name, desc;
    if (!PoolOf(t, a).NameAndType(u16(a[1]), name, desc))
        return Throw(t, "java/lang/IllegalArgumentException", "Wrong type at constant pool index");
    auto& sym = VM(t).Sym();
    return Ret(StringArray(t, {std::string(sym.Str(name)), std::string(sym.Str(desc))}));
}

// Boxing

struct BoxInfo {
    const char* cls;
    const char* desc;
};

BoxInfo BoxOf(BasicType bt) {
    switch (bt) {
    case BasicType::Boolean:
        return {"java/lang/Boolean", "(Z)Ljava/lang/Boolean;"};
    case BasicType::Byte:
        return {"java/lang/Byte", "(B)Ljava/lang/Byte;"};
    case BasicType::Char:
        return {"java/lang/Character", "(C)Ljava/lang/Character;"};
    case BasicType::Short:
        return {"java/lang/Short", "(S)Ljava/lang/Short;"};
    case BasicType::Int:
        return {"java/lang/Integer", "(I)Ljava/lang/Integer;"};
    case BasicType::Long:
        return {"java/lang/Long", "(J)Ljava/lang/Long;"};
    case BasicType::Float:
        return {"java/lang/Float", "(F)Ljava/lang/Float;"};
    default:
        return {"java/lang/Double", "(D)Ljava/lang/Double;"};
    }
}

u64 Canonical(BasicType bt, u64 raw) {
    switch (bt) {
    case BasicType::Boolean:
        return raw & 1;
    case BasicType::Byte:
        return u64(i64(i8(raw)));
    case BasicType::Char:
        return u16(raw);
    case BasicType::Short:
        return u64(i64(i16(raw)));
    case BasicType::Int:
        return u64(i64(i32(raw)));
    case BasicType::Float:
        return u32(raw);
    default:
        return raw;
    }
}

BasicType BoxedType(VmThread& t, Object* o) {
    static constexpr BasicType Types[] = {BasicType::Boolean, BasicType::Byte, BasicType::Char, BasicType::Short,
                                          BasicType::Int,     BasicType::Long, BasicType::Float, BasicType::Double};
    static RClass* const* boxes = [&] {
        static RClass* k[8];
        for (u32 i = 0; i < 8; ++i)
            k[i] = VM(t).Class(BoxOf(Types[i]).cls);
        return k;
    }();
    for (u32 i = 0; i < 8; ++i)
        if (o->klass == boxes[i])
            return Types[i];
    return BasicType::Void;
}

int WideningRank(BasicType b) {
    switch (b) {
    case BasicType::Byte:
        return 1;
    case BasicType::Short:
    case BasicType::Char:
        return 2;
    case BasicType::Int:
        return 3;
    case BasicType::Long:
        return 4;
    case BasicType::Float:
        return 5;
    case BasicType::Double:
        return 6;
    default:
        return 0;
    }
}

} // namespace

Object* BoxValue(VmThread& t, BasicType bt, u64 v) {
    if (bt == BasicType::Void)
        return nullptr;
    if (IsReference(bt))
        return reinterpret_cast<Object*>(v);
    // valueOf, so the cached boxes keep their identity; looked up once per type.
    static std::atomic<JMethod*> valueOf[16];
    JMethod* m = valueOf[u32(bt) & 15].load(std::memory_order_acquire);
    if (!m) {
        BoxInfo b = BoxOf(bt);
        m = VM(t).Method(b.cls, "valueOf", b.desc);
        valueOf[u32(bt) & 15].store(m, std::memory_order_release);
    }
    u64 arg = Canonical(bt, v);
    return reinterpret_cast<Object*>(VM(t).Call(t, m, &arg, 1));
}

// Applies a widening primitive conversion (JLS 5.1.2) from have to want, or fails.
bool Widen(BasicType have, BasicType want, u64 raw, u64& out) {
    raw = Canonical(have, raw);
    if (have == want) {
        out = raw;
        return true;
    }
    if (have == BasicType::Boolean || want == BasicType::Boolean || want == BasicType::Char ||
        WideningRank(want) <= WideningRank(have) || (have == BasicType::Char && want == BasicType::Short))
        return false;
    bool isFloat = have == BasicType::Float || have == BasicType::Double;
    f64 d = have == BasicType::Float ? f64(std::bit_cast<f32>(u32(raw))) : std::bit_cast<f64>(raw);
    i64 l = isFloat ? 0 : i64(raw);
    switch (want) {
    case BasicType::Short:
    case BasicType::Int:
    case BasicType::Long:
        out = u64(l);
        return true;
    case BasicType::Float:
        out = std::bit_cast<u32>(isFloat ? f32(d) : f32(l));
        return true;
    case BasicType::Double:
        out = std::bit_cast<u64>(isFloat ? d : f64(l));
        return true;
    default:
        return false;
    }
}

// Unboxes o and applies a widening primitive conversion to want.
bool UnboxValue(VmThread& t, Object* o, BasicType want, u64& out) {
    if (!o)
        return false;
    BasicType have = BoxedType(t, o);
    if (have == BasicType::Void)
        return false;
    static std::atomic<u32> offsets[16];
    u32 off = offsets[u32(have) & 15].load(std::memory_order_relaxed);
    if (!off) {
        off = Off(t, o->klass->Name(), "value");
        offsets[u32(have) & 15].store(off, std::memory_order_relaxed);
    }
    u64 raw = 0;
    std::memcpy(&raw, reinterpret_cast<u8*>(o) + off, BasicTypeSize(have));
    return Widen(have, want, raw, out);
}

namespace {

// java.lang.reflect.Array

Array* CheckArray(VmThread& t, Object* o) {
    if (!o) {
        Throw(t, "java/lang/NullPointerException");
        return nullptr;
    }
    if (!o->klass->isArray) {
        Throw(t, "java/lang/IllegalArgumentException", "Argument is not an array");
        return nullptr;
    }
    return static_cast<Array*>(o);
}

u64 ArrayGetLength(VmThread& t, const u64* a) {
    Array* arr = CheckArray(t, ArgRef(a, 0));
    return arr ? RetInt(arr->length) : 0;
}

u64 ArrayGet(VmThread& t, const u64* a) {
    Array* arr = CheckArray(t, ArgRef(a, 0));
    if (!arr)
        return 0;
    i32 i = ArgInt(a, 1);
    if (u32(i) >= u32(arr->length))
        return Throw(t, "java/lang/ArrayIndexOutOfBoundsException");
    BasicType bt = arr->klass->elemType;
    if (bt == BasicType::Object)
        return Ret(arr->Elements<Object*>()[i]);
    u64 raw = 0;
    std::memcpy(&raw, arr->Data() + (usize(i) << arr->klass->elemShift), usize(1) << arr->klass->elemShift);
    return Ret(BoxValue(t, bt, raw));
}

u64 ArraySet(VmThread& t, const u64* a) {
    Array* arr = CheckArray(t, ArgRef(a, 0));
    if (!arr)
        return 0;
    i32 i = ArgInt(a, 1);
    if (u32(i) >= u32(arr->length))
        return Throw(t, "java/lang/ArrayIndexOutOfBoundsException");
    BasicType bt = arr->klass->elemType;
    Object* v = ArgRef(a, 2);
    if (bt == BasicType::Object) {
        if (v && !VM(t).IsAssignable(v->klass, arr->klass->component))
            return Throw(t, "java/lang/IllegalArgumentException", "array element type mismatch");
        arr->Elements<Object*>()[i] = v;
        return 0;
    }
    u64 raw;
    if (!UnboxValue(t, v, bt, raw))
        return Throw(t, "java/lang/IllegalArgumentException", "argument type mismatch");
    std::memcpy(arr->Data() + (usize(i) << arr->klass->elemShift), &raw, usize(1) << arr->klass->elemShift);
    return 0;
}

// Array.getInt and friends: the element, widened to the accessor's type.
template <BasicType Want>
u64 ArrayGetPrimitive(VmThread& t, const u64* a) {
    Array* arr = CheckArray(t, ArgRef(a, 0));
    if (!arr)
        return 0;
    i32 i = ArgInt(a, 1);
    BasicType have = arr->klass->elemType;
    u64 raw = 0, out = 0;
    if (have == BasicType::Object || !Widen(have, Want, 0, out))
        return Throw(t, "java/lang/IllegalArgumentException", "Argument is not an array of primitive type");
    if (u32(i) >= u32(arr->length))
        return Throw(t, "java/lang/ArrayIndexOutOfBoundsException",
                     std::format("Index {} out of bounds for length {}", i, arr->length));
    std::memcpy(&raw, arr->Data() + (usize(i) << arr->klass->elemShift), usize(1) << arr->klass->elemShift);
    Widen(have, Want, raw, out);
    return out;
}

// Array.setInt and friends: the value, widened to the element type.
template <BasicType Have>
u64 ArraySetPrimitive(VmThread& t, const u64* a) {
    Array* arr = CheckArray(t, ArgRef(a, 0));
    if (!arr)
        return 0;
    i32 i = ArgInt(a, 1);
    BasicType want = arr->klass->elemType;
    u64 out = 0;
    if (want == BasicType::Object || !Widen(Have, want, a[2], out))
        return Throw(t, "java/lang/IllegalArgumentException", "argument type mismatch");
    if (u32(i) >= u32(arr->length))
        return Throw(t, "java/lang/ArrayIndexOutOfBoundsException",
                     std::format("Index {} out of bounds for length {}", i, arr->length));
    std::memcpy(arr->Data() + (usize(i) << arr->klass->elemShift), &out, usize(1) << arr->klass->elemShift);
    return 0;
}

u64 NewArray(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    if (!c)
        return Throw(t, "java/lang/NullPointerException");
    if (c->isPrimitive && c->jc->elementType == BasicType::Void)
        return Throw(t, "java/lang/IllegalArgumentException");
    return Ret(VM(t).NewArray(t, VM(t).ArrayClass(c), ArgInt(a, 1)));
}

u64 MultiNewArray(VmThread& t, const u64* a) {
    RClass* c = Of(t, ArgRef(a, 0));
    auto* dims = static_cast<Array*>(ArgRef(a, 1));
    std::vector<i32> d(dims->Elements<i32>(), dims->Elements<i32>() + dims->length);
    RClass* ac = c;
    for (usize i = 0; i < d.size(); ++i)
        ac = VM(t).ArrayClass(ac);
    return Ret(VM(t).Native().NewMultiArray(t, ac, d));
}

// Reflective member access: Rift substitutes these for the method-handle based accessors.

JField* FieldOf(VmThread& t, Object* field) {
    static const u32 clazz = Off(t, "java/lang/reflect/Field", "clazz"), slots = Off(t, "java/lang/reflect/Field", "slot");
    RClass* c = Of(t, field->At<Object*>(clazz));
    i32 slot = field->At<i32>(slots);
    return &c->jc->fields[slot];
}

u8* FieldAddress(VmThread& t, JField* f, Object* target) {
    Vm& vm = VM(t);
    if (f->IsStatic()) {
        if (!vm.Initialize(t, vm.Class(f->owner)))
            return nullptr;
        return vm.StaticAddress(f);
    }
    if (!target) {
        Throw(t, "java/lang/NullPointerException", "Cannot get field of null object");
        return nullptr;
    }
    if (!vm.IsAssignable(target->klass, vm.Class(f->owner))) {
        Throw(t, "java/lang/IllegalArgumentException",
              std::format("Can not get field {} on {}", vm.Sym().Str(f->name), target->klass->Name()));
        return nullptr;
    }
    return reinterpret_cast<u8*>(target) + vm.FieldOffset(f);
}

u64 ReadField(JField* f, u8* p) {
    u64 raw = 0;
    std::memcpy(&raw, p, IsReference(f->type) ? 8 : BasicTypeSize(f->type));
    return Canonical(f->type, raw);
}

u64 FieldGet(VmThread& t, const u64* a) {
    JField* f = FieldOf(t, ArgRef(a, 0));
    u8* p = FieldAddress(t, f, ArgRef(a, 1));
    return p ? Ret(BoxValue(t, f->type, ReadField(f, p))) : 0;
}

template <BasicType Want> u64 FieldGetPrimitive(VmThread& t, const u64* a) {
    JField* f = FieldOf(t, ArgRef(a, 0));
    u8* p = FieldAddress(t, f, ArgRef(a, 1));
    if (!p)
        return 0;
    if (IsReference(f->type))
        return Throw(t, "java/lang/IllegalArgumentException", "field is not primitive");
    RootScope roots(t);
    Object* boxed = roots(BoxValue(t, f->type, ReadField(f, p)));
    u64 out;
    if (!UnboxValue(t, boxed, Want, out))
        return Throw(t, "java/lang/IllegalArgumentException", "field type mismatch");
    return out;
}

u64 FieldSet(VmThread& t, const u64* a) {
    JField* f = FieldOf(t, ArgRef(a, 0));
    u8* p = FieldAddress(t, f, ArgRef(a, 1));
    if (!p)
        return 0;
    Object* v = ArgRef(a, 2);
    if (IsReference(f->type)) {
        // The field's type, per thread for the fields set recently.
        struct Recent {
            JField* f;
            RClass* type;
        };
        thread_local Recent recent[64];
        Recent& r = recent[(reinterpret_cast<uintptr_t>(f) >> 4) & 63];
        if (r.f != f)
            r = {f, VM(t).Class(ClassFromDesc(t, VM(t).Sym().Str(f->desc)))};
        RClass* ft = r.type;
        if (v && ft && !VM(t).IsAssignable(v->klass, ft))
            return Throw(t, "java/lang/IllegalArgumentException",
                         "Can not set field to " + std::string(v->klass->Name()));
        *reinterpret_cast<Object**>(p) = v;
        return 0;
    }
    u64 raw;
    if (!UnboxValue(t, v, f->type, raw))
        return Throw(t, "java/lang/IllegalArgumentException", "Can not set primitive field");
    std::memcpy(p, &raw, BasicTypeSize(f->type));
    return 0;
}

template <BasicType Have> u64 FieldSetPrimitive(VmThread& t, const u64* a) {
    RootScope roots(t);
    Object* boxed = roots(BoxValue(t, Have, a[2]));
    u64 args[] = {a[0], a[1], Ret(boxed)};
    return FieldSet(t, args);
}

JMethod* MethodOf(VmThread& t, Object* m, std::string_view cls) {
    static const u32 methodClazz = Off(t, "java/lang/reflect/Method", "clazz");
    static const u32 methodSlot = Off(t, "java/lang/reflect/Method", "slot");
    static const u32 ctorClazz = Off(t, "java/lang/reflect/Constructor", "clazz");
    static const u32 ctorSlot = Off(t, "java/lang/reflect/Constructor", "slot");
    bool ctor = cls == "java/lang/reflect/Constructor";
    RClass* c = Of(t, m->At<Object*>(ctor ? ctorClazz : methodClazz));
    i32 slot = m->At<i32>(ctor ? ctorSlot : methodSlot);
    return &c->jc->methods[slot];
}

bool UnpackArgs(VmThread& t, JMethod* m, Array* args, std::vector<u64>& out) {
    Vm& vm = VM(t);
    MethodDescIterator it(vm.Sym().Str(m->desc));
    TypeDesc td;
    i32 i = 0;
    i32 n = args ? args->length : 0;
    while (it.Next(td)) {
        if (i >= n) {
            Throw(t, "java/lang/IllegalArgumentException", "wrong number of arguments");
            return false;
        }
        Object* v = args->Elements<Object*>()[i++];
        if (IsReference(td.type)) {
            RClass* pc = vm.Class(ClassFromDesc(t, td.text));
            if (v && pc && !vm.IsAssignable(v->klass, pc)) {
                Throw(t, "java/lang/IllegalArgumentException", "argument type mismatch");
                return false;
            }
            out.push_back(Ret(v));
        } else {
            u64 raw;
            if (!UnboxValue(t, v, td.type, raw)) {
                Throw(t, "java/lang/IllegalArgumentException", "argument type mismatch");
                return false;
            }
            out.push_back(raw);
        }
    }
    if (i != n) {
        Throw(t, "java/lang/IllegalArgumentException", "wrong number of arguments");
        return false;
    }
    return true;
}

void WrapInvocationException(VmThread& t) {
    Object* cause = t.exception;
    t.exception = nullptr;
    Vm& vm = VM(t);
    RootScope roots(t);
    roots(cause);
    RClass* ite = vm.Class("java/lang/reflect/InvocationTargetException");
    if (!vm.Initialize(t, ite))
        return;
    Object* e = roots(vm.New(t, ite));
    vm.Call(t, vm.Method("java/lang/reflect/InvocationTargetException", "<init>", "(Ljava/lang/Throwable;)V"),
            {Ret(e), Ret(cause)});
    if (!t.exception)
        t.exception = e;
}

u64 MethodInvoke(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    JMethod* m = MethodOf(t, ArgRef(a, 0), "java/lang/reflect/Method");
    Object* target = ArgRef(a, 1);
    std::vector<u64> args;
    RClass* owner = vm.Class(m->owner);
    if (!m->IsStatic()) {
        if (!target)
            return Throw(t, "java/lang/NullPointerException");
        if (!vm.IsAssignable(target->klass, owner))
            return Throw(t, "java/lang/IllegalArgumentException", "object is not an instance of declaring class");
        args.push_back(Ret(target));
    } else if (!vm.Initialize(t, owner)) {
        return 0;
    }
    if (!UnpackArgs(t, m, static_cast<Array*>(ArgRef(a, 2)), args))
        return 0;
    JMethod* callee = m;
    if (!m->IsStatic() && !m->IsPrivate())
        callee = vm.Dispatch(target->klass, m);
    if (!callee)
        return Throw(t, "java/lang/AbstractMethodError");
    u64 r = vm.Call(t, callee, args.data(), u32(args.size()));
    if (t.exception) {
        WrapInvocationException(t);
        return 0;
    }
    return Ret(BoxValue(t, m->returnType, r));
}

u64 ConstructorNewInstance(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    JMethod* m = MethodOf(t, ArgRef(a, 0), "java/lang/reflect/Constructor");
    RClass* c = vm.Class(m->owner);
    if (c->jc->IsAbstract())
        return Throw(t, "java/lang/InstantiationException", c->Name());
    if (!vm.Initialize(t, c))
        return 0;
    RootScope roots(t);
    Object* o = roots(vm.New(t, c));
    std::vector<u64> args{Ret(o)};
    if (!UnpackArgs(t, m, static_cast<Array*>(ArgRef(a, 1)), args))
        return 0;
    vm.Call(t, m, args.data(), u32(args.size()));
    if (t.exception) {
        WrapInvocationException(t);
        return 0;
    }
    return Ret(o);
}

// Executable.getParameters0: Parameter objects from the MethodParameters attribute, or null without one.
u64 GetParameters0(VmThread& t, const u64* a) {
    Vm& vm = VM(t);
    Object* exec = ArgRef(a, 0);
    JMethod* m = MethodOf(t, exec, exec->klass->Name());
    if (!m->info)
        return 0;
    auto params = m->info->Extras().parameters;
    if (params.empty())
        return 0;
    if (params.size() != ParamClasses(t, vm.Sym().Str(m->desc)).size())
        return Throw(t, "java/lang/reflect/MalformedParametersException",
                     "Wrong number of parameters in MethodParameters attribute");
    RClass* pc = vm.Class("java/lang/reflect/Parameter");
    JMethod* init = vm.Method("java/lang/reflect/Parameter", "<init>",
                              "(Ljava/lang/String;ILjava/lang/reflect/Executable;I)V");
    RootScope roots(t);
    auto* arr = static_cast<Array*>(roots(vm.NewArray(t, vm.ArrayClass(pc), i32(params.size()))));
    if (!arr)
        return 0;
    for (usize i = 0; i < params.size(); ++i) {
        const MethodParameter& p = params[i];
        RootScope inner(t);
        Object* name = nullptr;
        if (p.name.id) {
            std::string_view n = vm.Sym().Str(p.name);
            if (n.empty() || n.find_first_of(".;[/") != std::string_view::npos)
                return Throw(t, "java/lang/reflect/MalformedParametersException", "Invalid parameter name \"" +
                                                                                     std::string(n) + "\"");
            name = inner(vm.Intern(t, Str(t, n)));
        }
        if (p.access & ~(AccFinal | 0x1000 | 0x8000))
            return Throw(t, "java/lang/reflect/MalformedParametersException", "Invalid parameter modifiers");
        Object* o = inner(vm.New(t, pc));
        if (!o)
            return 0;
        u64 args[] = {Ret(o), Ret(name), u64(i64(p.access)), Ret(exec), u64(i)};
        vm.Call(t, init, args, 5);
        if (t.exception)
            return 0;
        arr->Elements<Object*>()[i] = o;
    }
    return Ret(arr);
}

u64 ExecutableTypeAnnotationBytes0(VmThread& t, const u64* a) {
    Object* exec = ArgRef(a, 0);
    JMethod* m = MethodOf(t, exec, exec->klass->Name());
    return m->info ? Ret(ByteArray(t, m->info->Extras().typeAnnotations)) : 0;
}

u64 FieldTypeAnnotationBytes0(VmThread& t, const u64* a) {
    JField* f = FieldOf(t, ArgRef(a, 0));
    return f->info ? Ret(ByteArray(t, f->info->typeAnnotations)) : 0;
}

// ConstantPool.getMethodAt0 and getFieldAt0: the member a Methodref or Fieldref names, resolved as the JVM does.
std::pair<RClass*, u32> ResolveMemberRef(VmThread& t, const u64* a, bool field) {
    MemberRef ref;
    if (!PoolOf(t, a).Member(u16(a[1]), ref)) {
        Throw(t, "java/lang/IllegalArgumentException", "Wrong type at constant pool index");
        return {nullptr, 0};
    }
    Vm& vm = VM(t);
    JClass* owner = vm.U().Lookup(ref.owner);
    if (!owner) {
        Throw(t, "java/lang/NoClassDefFoundError", std::string(vm.Sym().Str(ref.owner)));
        return {nullptr, 0};
    }
    std::vector<RClass*> search{vm.Class(owner)};
    for (usize i = 0; i < search.size(); ++i) {
        RClass* c = search[i];
        if (field) {
            for (u32 s = 0; s < c->jc->fields.size(); ++s)
                if (c->jc->fields[s].name == ref.name && c->jc->fields[s].desc == ref.desc)
                    return {c, s};
        } else {
            for (u32 s = 0; s < c->jc->methods.size(); ++s)
                if (c->jc->methods[s].name == ref.name && c->jc->methods[s].desc == ref.desc)
                    return {c, s};
        }
        if (c->super)
            search.push_back(c->super);
        for (JClass* i : c->jc->interfaces)
            search.push_back(vm.Class(i));
    }
    Throw(t, field ? "java/lang/NoSuchFieldError" : "java/lang/NoSuchMethodError",
          std::string(vm.Sym().Str(ref.name)));
    return {nullptr, 0};
}

// The reflective object for the member at slot, found among those the declared-members natives make.
Object* DeclaredMember(VmThread& t, RClass* c, u32 slot, u64 (*list)(VmThread&, const u64*), std::string_view cls) {
    Vm& vm = VM(t);
    RootScope roots(t);
    Object* mirror = roots(vm.Mirror(t, c));
    u64 args[] = {Ret(mirror), 0};
    auto* arr = static_cast<Array*>(roots(reinterpret_cast<Object*>(list(t, args))));
    if (!arr)
        return nullptr;
    u32 slotOff = Off(t, cls, "slot");
    for (i32 i = 0; i < arr->length; ++i)
        if (Object* o = arr->Elements<Object*>()[i]; o && u32(o->At<i32>(slotOff)) == slot)
            return o;
    return nullptr;
}

u64 CpGetMethodAt(VmThread& t, const u64* a) {
    auto [c, slot] = ResolveMemberRef(t, a, false);
    if (!c)
        return 0;
    if (VM(t).Sym().Str(c->jc->methods[slot].name) == "<init>")
        return Ret(DeclaredMember(t, c, slot, GetDeclaredConstructors0, "java/lang/reflect/Constructor"));
    RootScope roots(t);
    Object* mirror = roots(VM(t).Mirror(t, c));
    return Ret(NewMethodObject(t, Ret(mirror), c, slot));
}

u64 CpGetFieldAt(VmThread& t, const u64* a) {
    auto [c, slot] = ResolveMemberRef(t, a, true);
    return c ? Ret(DeclaredMember(t, c, slot, GetDeclaredFields0, "java/lang/reflect/Field")) : 0;
}

} // namespace

void RegisterReflectNatives(Natives& n) {
    constexpr std::string_view C = "java/lang/Class";
    n.Register(C, "registerNatives", "()V", Noop);
    n.Register(C, "forName0", "",
               ForName0);
    n.Register(C, "isInstance", "(Ljava/lang/Object;)Z", IsInstance);
    n.Register(C, "isAssignableFrom", "(Ljava/lang/Class;)Z", IsAssignableFrom);
    n.Register(C, "initClassName", "()Ljava/lang/String;", InitClassName);
    n.Register(C, "getSuperclass", "()Ljava/lang/Class;", GetSuperclass);
    n.Register(C, "getInterfaces0", "()[Ljava/lang/Class;", GetInterfaces0);
    n.Register(C, "getEnclosingMethod0", "()[Ljava/lang/Object;", GetEnclosingMethod0);
    n.Register(C, "getDeclaringClass0", "()Ljava/lang/Class;", GetDeclaringClass0);
    n.Register(C, "getSimpleBinaryName0", "()Ljava/lang/String;", GetSimpleBinaryName0);
    n.Register(C, "getPrimitiveClass", "(Ljava/lang/String;)Ljava/lang/Class;", GetPrimitiveClass);
    n.Register(C, "getGenericSignature0", "()Ljava/lang/String;", GetGenericSignature0);
    n.Register(C, "getRawAnnotations", "()[B", GetRawAnnotations);
    n.Register(C, "getRawTypeAnnotations", "()[B", GetRawTypeAnnotations);
    n.Register(C, "getConstantPool", "()Ljdk/internal/reflect/ConstantPool;", GetConstantPool);
    n.Register(C, "getDeclaredFields0", "(Z)[Ljava/lang/reflect/Field;", GetDeclaredFields0);
    n.Register(C, "getDeclaredMethods0", "(Z)[Ljava/lang/reflect/Method;", GetDeclaredMethods0);
    n.Register(C, "getDeclaredConstructors0", "(Z)[Ljava/lang/reflect/Constructor;", GetDeclaredConstructors0);
    n.Register(C, "getDeclaredClasses0", "()[Ljava/lang/Class;", GetDeclaredClasses0);
    n.Register(C, "getRecordComponents0", "()[Ljava/lang/reflect/RecordComponent;", GetRecordComponents0);
    n.Register("java/io/ObjectStreamClass", "initNative", "()V", Noop);
    n.Register("java/io/ObjectStreamClass", "hasStaticInitializer", "(Ljava/lang/Class;)Z", HasStaticInitializer);
    n.Register(C, "isRecord0", "()Z", IsRecord0);
    n.Register(C, "desiredAssertionStatus0", "(Ljava/lang/Class;)Z", False);
    n.Register(C, "getNestHost0", "()Ljava/lang/Class;", GetNestHost0);
    n.Register(C, "getNestMembers0", "()[Ljava/lang/Class;", Null);
    n.Register(C, "isHidden", "()Z", IsHidden);
    n.Register(C, "getPermittedSubclasses0", "()[Ljava/lang/Class;", GetPermittedSubclasses0);
    n.Register(C, "getClassFileVersion0", "()I", GetClassFileVersion0);
    n.Register(C, "getClassAccessFlagsRaw0", "()I", GetClassAccessFlagsRaw0);

    constexpr std::string_view P = "jdk/internal/reflect/ConstantPool";
    n.Register(P, "getSize0", "()I", CpGetSize);
    n.Register(P, "getUTF8At0", "(I)Ljava/lang/String;", CpGetUtf8At);
    n.Register(P, "getIntAt0", "(I)I", CpGetIntAt);
    n.Register(P, "getLongAt0", "(I)J", CpGetLongAt);
    n.Register(P, "getFloatAt0", "(I)F", CpGetFloatAt);
    n.Register(P, "getDoubleAt0", "(I)D", CpGetDoubleAt);
    n.Register(P, "getStringAt0", "(I)Ljava/lang/String;", CpGetStringAt);
    n.Register(P, "getClassAt0", "(I)Ljava/lang/Class;", CpGetClassAt);
    n.Register(P, "getClassAtIfLoaded0", "(I)Ljava/lang/Class;", CpGetClassAt);
    n.Register(P, "getMethodAt0", "(I)Ljava/lang/reflect/Member;", CpGetMethodAt);
    n.Register(P, "getMethodAtIfLoaded0", "(I)Ljava/lang/reflect/Member;", CpGetMethodAt);
    n.Register(P, "getFieldAt0", "(I)Ljava/lang/reflect/Field;", CpGetFieldAt);
    n.Register(P, "getFieldAtIfLoaded0", "(I)Ljava/lang/reflect/Field;", CpGetFieldAt);
    n.Register("java/lang/reflect/Executable", "getParameters0", "()[Ljava/lang/reflect/Parameter;", GetParameters0);
    n.Register("java/lang/reflect/Executable", "getTypeAnnotationBytes0", "()[B", ExecutableTypeAnnotationBytes0);
    n.Register("java/lang/reflect/Field", "getTypeAnnotationBytes0", "()[B", FieldTypeAnnotationBytes0);
    n.Register(P, "getTagAt0", "(I)B", CpGetTagAt);
    n.Register(P, "getClassRefIndexAt0", "(I)I", CpGetClassRefIndexAt);
    n.Register(P, "getNameAndTypeRefIndexAt0", "(I)I", CpGetNameAndTypeRefIndexAt);
    n.Register(P, "getMemberRefInfoAt0", "(I)[Ljava/lang/String;", CpGetMemberRefInfoAt);
    n.Register(P, "getNameAndTypeRefInfoAt0", "(I)[Ljava/lang/String;", CpGetNameAndTypeRefInfoAt);

    constexpr std::string_view A = "java/lang/reflect/Array";
    n.Register(A, "getLength", "(Ljava/lang/Object;)I", ArrayGetLength);
    n.Register(A, "get", "(Ljava/lang/Object;I)Ljava/lang/Object;", ArrayGet);
    n.Register(A, "set", "(Ljava/lang/Object;ILjava/lang/Object;)V", ArraySet);
    n.Register(A, "newArray", "(Ljava/lang/Class;I)Ljava/lang/Object;", NewArray);
    n.Register(A, "getBoolean", "(Ljava/lang/Object;I)Z", ArrayGetPrimitive<BasicType::Boolean>);
    n.Register(A, "setBoolean", "(Ljava/lang/Object;IZ)V", ArraySetPrimitive<BasicType::Boolean>);
    n.Register(A, "getByte", "(Ljava/lang/Object;I)B", ArrayGetPrimitive<BasicType::Byte>);
    n.Register(A, "setByte", "(Ljava/lang/Object;IB)V", ArraySetPrimitive<BasicType::Byte>);
    n.Register(A, "getChar", "(Ljava/lang/Object;I)C", ArrayGetPrimitive<BasicType::Char>);
    n.Register(A, "setChar", "(Ljava/lang/Object;IC)V", ArraySetPrimitive<BasicType::Char>);
    n.Register(A, "getShort", "(Ljava/lang/Object;I)S", ArrayGetPrimitive<BasicType::Short>);
    n.Register(A, "setShort", "(Ljava/lang/Object;IS)V", ArraySetPrimitive<BasicType::Short>);
    n.Register(A, "getInt", "(Ljava/lang/Object;I)I", ArrayGetPrimitive<BasicType::Int>);
    n.Register(A, "setInt", "(Ljava/lang/Object;II)V", ArraySetPrimitive<BasicType::Int>);
    n.Register(A, "getLong", "(Ljava/lang/Object;I)J", ArrayGetPrimitive<BasicType::Long>);
    n.Register(A, "setLong", "(Ljava/lang/Object;IJ)V", ArraySetPrimitive<BasicType::Long>);
    n.Register(A, "getFloat", "(Ljava/lang/Object;I)F", ArrayGetPrimitive<BasicType::Float>);
    n.Register(A, "setFloat", "(Ljava/lang/Object;IF)V", ArraySetPrimitive<BasicType::Float>);
    n.Register(A, "getDouble", "(Ljava/lang/Object;I)D", ArrayGetPrimitive<BasicType::Double>);
    n.Register(A, "setDouble", "(Ljava/lang/Object;ID)V", ArraySetPrimitive<BasicType::Double>);
    n.Register(A, "multiNewArray", "(Ljava/lang/Class;[I)Ljava/lang/Object;", MultiNewArray);

    constexpr std::string_view F = "java/lang/reflect/Field";
    n.Register(F, "get", "(Ljava/lang/Object;)Ljava/lang/Object;", FieldGet);
    n.Register(F, "getBoolean", "(Ljava/lang/Object;)Z", FieldGetPrimitive<BasicType::Boolean>);
    n.Register(F, "getByte", "(Ljava/lang/Object;)B", FieldGetPrimitive<BasicType::Byte>);
    n.Register(F, "getChar", "(Ljava/lang/Object;)C", FieldGetPrimitive<BasicType::Char>);
    n.Register(F, "getShort", "(Ljava/lang/Object;)S", FieldGetPrimitive<BasicType::Short>);
    n.Register(F, "getInt", "(Ljava/lang/Object;)I", FieldGetPrimitive<BasicType::Int>);
    n.Register(F, "getLong", "(Ljava/lang/Object;)J", FieldGetPrimitive<BasicType::Long>);
    n.Register(F, "getFloat", "(Ljava/lang/Object;)F", FieldGetPrimitive<BasicType::Float>);
    n.Register(F, "getDouble", "(Ljava/lang/Object;)D", FieldGetPrimitive<BasicType::Double>);
    n.Register(F, "set", "(Ljava/lang/Object;Ljava/lang/Object;)V", FieldSet);
    n.Register(F, "setBoolean", "(Ljava/lang/Object;Z)V", FieldSetPrimitive<BasicType::Boolean>);
    n.Register(F, "setByte", "(Ljava/lang/Object;B)V", FieldSetPrimitive<BasicType::Byte>);
    n.Register(F, "setChar", "(Ljava/lang/Object;C)V", FieldSetPrimitive<BasicType::Char>);
    n.Register(F, "setShort", "(Ljava/lang/Object;S)V", FieldSetPrimitive<BasicType::Short>);
    n.Register(F, "setInt", "(Ljava/lang/Object;I)V", FieldSetPrimitive<BasicType::Int>);
    n.Register(F, "setLong", "(Ljava/lang/Object;J)V", FieldSetPrimitive<BasicType::Long>);
    n.Register(F, "setFloat", "(Ljava/lang/Object;F)V", FieldSetPrimitive<BasicType::Float>);
    n.Register(F, "setDouble", "(Ljava/lang/Object;D)V", FieldSetPrimitive<BasicType::Double>);
    n.Register("jdk/internal/reflect/DirectMethodHandleAccessor$NativeAccessor", "invoke0",
               "(Ljava/lang/reflect/Method;Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;", MethodInvoke);
    n.Register("jdk/internal/reflect/DirectConstructorHandleAccessor$NativeAccessor", "newInstance0",
               "(Ljava/lang/reflect/Constructor;[Ljava/lang/Object;)Ljava/lang/Object;", ConstructorNewInstance);
}

} // namespace Rift::Runtime
