#include "Rift/Lib/Natives/Support.h"
#include "Rift/Universe/SpeciesGenerator.h"

namespace Rift::Runtime {

namespace {

constexpr i32 IsMethod = 0x00010000;
constexpr i32 IsConstructor = 0x00020000;
constexpr i32 IsField = 0x00040000;
constexpr i32 TrustedFinal = 0x00200000;
constexpr i32 KindShift = 24;

enum RefKind : i32 { GetField = 1, GetStatic, PutField, PutStatic, InvokeVirtual, InvokeStatic, InvokeSpecial,
                     NewInvokeSpecial, InvokeInterface };

std::string Descriptor(RClass* c) {
    if (c->isPrimitive)
        return std::string(1, BasicTypeChar(c->jc->elementType));
    if (c->isArray)
        return std::string(c->Name());
    return "L" + std::string(c->Name()) + ";";
}

u32 MemberOff(VmThread& t, std::string_view field) { return Off(t, "java/lang/invoke/MemberName", field); }

std::unordered_map<Object*, JField*>& FieldMembers() {
    static std::unordered_map<Object*, JField*> map;
    return map;
}

std::unordered_map<Object*, JMethod*>& MethodMembers() {
    static std::unordered_map<Object*, JMethod*> map;
    return map;
}

i32 FieldFlags(RClass* owner, JField* f, i32 refKind) {
    if (f->IsStatic() && refKind == GetField)
        refKind = GetStatic;
    if (f->IsStatic() && refKind == PutField)
        refKind = PutStatic;
    bool record = owner->jc->file && owner->jc->file->isRecord;
    i32 flags = (f->access & 0x50df) | IsField | (refKind << KindShift);
    if (f->IsFinal() && (f->IsStatic() || record))
        flags |= TrustedFinal;
    return flags;
}

u64 Resolve(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* self = ArgRef(a, 0);
    bool speculative = a[3] & 1;
    RClass* owner = vm.FromMirror(self->At<Object*>(MemberOff(t, "clazz")));
    Object* nameObj = self->At<Object*>(MemberOff(t, "name"));
    Object* type = self->At<Object*>(MemberOff(t, "type"));
    i32 flags = self->At<i32>(MemberOff(t, "flags"));
    if (!owner || !nameObj || !type)
        return Throw(t, "java/lang/IllegalArgumentException", "unresolvable member");
    std::string name = vm.StringUtf8(nameObj);
    i32 refKind = (flags >> KindShift) & 0xf;
    if (flags & IsField) {
        RClass* ft = vm.FromMirror(type);
        std::string desc = Descriptor(ft);
        JField* f = vm.FindField(owner->jc, name, desc);
        if (!f) {
            if (speculative)
                return 0;
            return Throw(t, "java/lang/NoSuchFieldError", name);
        }
        RClass* declaring = vm.Class(f->owner);
        self->At<Object*>(MemberOff(t, "clazz")) = vm.Mirror(t, declaring);
        self->At<i32>(MemberOff(t, "flags")) = FieldFlags(declaring, f, refKind);
        FieldMembers()[self] = f;
        return a[0];
    }
    std::string desc;
    if (type->klass == vm.wk.string) {
        desc = vm.StringUtf8(type);
    } else {
        JMethod* toDesc = vm.Method("java/lang/invoke/MethodType", "toMethodDescriptorString", "()Ljava/lang/String;");
        auto* s = reinterpret_cast<Object*>(vm.Call(t, toDesc, {Ret(type)}));
        if (t.exception)
            return 0;
        desc = vm.StringUtf8(s);
    }
    JMethod* m = vm.FindMethod(owner->jc, name, desc);
    // Signature polymorphic methods take any type: invokeBasic, linkToStatic and the like.
    if (!m)
        for (JMethod& candidate : owner->jc->methods)
            if (candidate.signaturePolymorphic && vm.Sym().Str(candidate.name) == name)
                m = &candidate;
    if (!m) {
        if (speculative)
            return 0;
        return Throw(t, "java/lang/NoSuchMethodError", name + desc);
    }
    i32 kind = flags & IsConstructor ? IsConstructor : IsMethod;
    if (m->IsStatic())
        refKind = InvokeStatic;
    self->At<Object*>(MemberOff(t, "clazz")) = vm.Mirror(t, vm.Class(m->owner));
    self->At<i32>(MemberOff(t, "flags")) = (m->access & 0x1dff) | kind | (refKind << KindShift);
    MethodMembers()[self] = m;
    return a[0];
}

u64 Init(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* self = ArgRef(a, 0);
    Object* ref = ArgRef(a, 1);
    std::string_view cls = ref->klass->Name();
    if (cls == "java/lang/reflect/Field") {
        RClass* owner = vm.FromMirror(ref->At<Object*>(Off(t, cls, "clazz")));
        JField* f = &owner->jc->fields[ref->At<i32>(Off(t, cls, "slot"))];
        self->At<Object*>(MemberOff(t, "clazz")) = vm.Mirror(t, owner);
        self->At<i32>(MemberOff(t, "flags")) = FieldFlags(owner, f, f->IsStatic() ? GetStatic : GetField);
        FieldMembers()[self] = f;
        return 0;
    }
    RClass* owner = vm.FromMirror(ref->At<Object*>(Off(t, cls, "clazz")));
    JMethod* m = &owner->jc->methods[ref->At<i32>(Off(t, cls, "slot"))];
    bool ctor = cls == "java/lang/reflect/Constructor";
    i32 refKind = ctor ? NewInvokeSpecial
                  : m->IsStatic() ? InvokeStatic
                  : owner->jc->IsInterface() ? InvokeInterface
                  : m->IsPrivate() ? InvokeSpecial
                                   : InvokeVirtual;
    self->At<Object*>(MemberOff(t, "clazz")) = vm.Mirror(t, owner);
    self->At<i32>(MemberOff(t, "flags")) =
        (m->access & 0x1dff) | (ctor ? IsConstructor : IsMethod) | (refKind << KindShift);
    MethodMembers()[self] = m;
    return 0;
}

JField* MemberField(VmThread& t, Object* self) {
    auto it = FieldMembers().find(self);
    if (it == FieldMembers().end()) {
        Throw(t, "java/lang/InternalError", "unresolved field member");
        return nullptr;
    }
    return it->second;
}

u64 ObjectFieldOffset(VmThread& t, const u64* a) {
    JField* f = MemberField(t, ArgRef(a, 0));
    return f ? RetLong(V(t).FieldOffset(f)) : 0;
}

u64 StaticFieldBase(VmThread& t, const u64* a) {
    JField* f = MemberField(t, ArgRef(a, 0));
    return f ? Ret(V(t).Mirror(t, V(t).Class(f->owner))) : 0;
}

// MethodHandleNatives.getMemberVMInfo: {vmindex, vmtarget}, a field's offset and class, or a method's member.
u64 GetMemberVMInfo(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    Object* self = ArgRef(a, 0);
    RootScope roots(t);
    roots(self);
    auto* out = static_cast<Array*>(roots(vm.NewArray(t, vm.wk.objectArray, 2)));
    if (!out)
        return 0;
    i64 index = -1;
    Object* target = self;
    if (auto it = FieldMembers().find(self); it != FieldMembers().end()) {
        JField* f = it->second;
        index = f->IsStatic() ? vm.StaticAddress(f) - reinterpret_cast<u8*>(vm.Mirror(t, vm.Class(f->owner)))
                              : i64(vm.FieldOffset(f));
        target = vm.Mirror(t, vm.Class(f->owner));
    }
    RClass* longClass = vm.Class("java/lang/Long");
    if (!vm.Initialize(t, longClass))
        return 0;
    roots(target);
    Object* boxed = reinterpret_cast<Object*>(
        vm.Call(t, vm.Method("java/lang/Long", "valueOf", "(J)Ljava/lang/Long;"), {u64(index)}));
    if (t.exception)
        return 0;
    out->Elements<Object*>()[0] = boxed;
    out->Elements<Object*>()[1] = target;
    return Ret(out);
}

// CallSite.setTargetNormal and setTargetVolatile: the store of CallSite.target.
u64 SetCallSiteTarget(VmThread& t, const u64* a) {
    Object* site = ArgRef(a, 0);
    std::atomic_ref<Object*>(site->At<Object*>(Off(t, "java/lang/invoke/CallSite", "target")))
        .store(ArgRef(a, 1), std::memory_order_seq_cst);
    return 0;
}

// MethodHandleNatives.copyOutBootstrapArguments: Rift resolves a bootstrap method's static arguments before the
// call, so the class library never pulls them lazily.
u64 CopyOutBootstrapArguments(VmThread& t, const u64*) {
    return Throw(t, "java/lang/InternalError", "bootstrap arguments are resolved eagerly");
}

u64 StaticFieldOffset(VmThread& t, const u64* a) {
    JField* f = MemberField(t, ArgRef(a, 0));
    if (!f)
        return 0;
    Vm& vm = V(t);
    Object* mirror = vm.Mirror(t, vm.Class(f->owner));
    return RetLong(i64(vm.StaticAddress(f) - reinterpret_cast<u8*>(mirror)));
}

u64 Expand(VmThread&, const u64*) { return 0; }

} // namespace

template <typename Map> void ForwardKeys(Map& map, const std::function<Object*(Object*)>& forward) {
    std::vector<std::pair<Object*, typename Map::mapped_type>> moved;
    for (auto it = map.begin(); it != map.end();) {
        Object* n = forward(it->first);
        if (n == it->first) {
            ++it;
            continue;
        }
        if (n)
            moved.emplace_back(n, it->second);
        it = map.erase(it);
    }
    for (auto& [o, v] : moved)
        map.emplace(o, v);
}

void ForwardMembers(const std::function<Object*(Object*)>& forward) {
    ForwardKeys(FieldMembers(), forward);
    ForwardKeys(MethodMembers(), forward);
}

JMethod* ResolvedMember(Object* memberName) {
    auto it = MethodMembers().find(memberName);
    return it == MethodMembers().end() ? nullptr : it->second;
}

namespace {

// Method handles run by interpreting their lambda forms here: each name of a form calls a method, another handle or
// a linkTo* entry, so handles need no generated bytecode and work in a closed world.

constexpr std::string_view MH = "java/lang/invoke/MethodHandle";
constexpr std::string_view LF = "java/lang/invoke/LambdaForm";
constexpr std::string_view LFName = "java/lang/invoke/LambdaForm$Name";
constexpr std::string_view NF = "java/lang/invoke/LambdaForm$NamedFunction";

u64 ExecuteForm(VmThread& t, Object* mh, const u64* args, u32 argc);

// The basic type of a descriptor character: sub-int types travel as int, arrays as references.
char BasicChar(char c) {
    switch (c) {
    case 'Z': case 'B': case 'S': case 'C': case 'I': return 'I';
    case '[': return 'L';
    default: return c;
    }
}

std::vector<char> ParamChars(std::string_view desc) {
    std::vector<char> out;
    for (usize i = 1; i < desc.size() && desc[i] != ')'; ++i) {
        char c = desc[i];
        out.push_back(BasicChar(c));
        while (desc[i] == '[')
            ++i;
        if (desc[i] == 'L')
            i = desc.find(';', i);
    }
    return out;
}

// A boxed constant of a form, as the raw value of a parameter of basic type want.
u64 Unbox(VmThread& t, Object* o, char want) {
    if (!o || want == 'L')
        return Ret(o);
    std::string_view cls = o->klass->Name();
    u32 off = Off(t, cls, "value");
    if (cls == "java/lang/Integer") return RetInt(o->At<i32>(off));
    if (cls == "java/lang/Long") return u64(o->At<i64>(off));
    if (cls == "java/lang/Float") return u64(o->At<u32>(off));
    if (cls == "java/lang/Double") return o->At<u64>(off);
    if (cls == "java/lang/Boolean") return u64(o->At<u8>(off) != 0);
    if (cls == "java/lang/Byte") return RetInt(o->At<i8>(off));
    if (cls == "java/lang/Short") return RetInt(o->At<i16>(off));
    if (cls == "java/lang/Character") return u64(o->At<u16>(off));
    return Ret(o);
}

JMethod* MemberMethod(VmThread& t, Object* member) {
    if (JMethod* m = ResolvedMember(member))
        return m;
    u64 a[4] = {Ret(member), 0, 0, 0};
    Resolve(t, a);
    return t.exception ? nullptr : ResolvedMember(member);
}

// The field a member names, resolving it first; null for a method member.
JField* MemberFieldOrNull(VmThread& t, Object* member) {
    if (!(member->At<i32>(MemberOff(t, "flags")) & IsField))
        return nullptr;
    auto it = FieldMembers().find(member);
    if (it != FieldMembers().end())
        return it->second;
    u64 a[4] = {Ret(member), 0, 0, 0};
    Resolve(t, a);
    it = FieldMembers().find(member);
    return it == FieldMembers().end() ? nullptr : it->second;
}

i32 MemberKind(VmThread& t, Object* member) { return (member->At<i32>(MemberOff(t, "flags")) >> KindShift) & 0xf; }

u64 CallMethod(VmThread& t, JMethod* m, i32 refKind, std::vector<u64>& av);

// A form name whose function is a field: getstatic, getfield, putstatic or putfield.
u64 AccessField(VmThread& t, JField* f, i32 refKind, const std::vector<u64>& av) {
    Vm& vm = V(t);
    bool isStatic = f->IsStatic();
    if (isStatic && !vm.Initialize(t, vm.Class(f->owner)))
        return 0;
    u8* base;
    if (isStatic) {
        base = vm.StaticAddress(f);
    } else {
        auto* o = reinterpret_cast<Object*>(av.empty() ? 0 : av[0]);
        if (!o)
            return Throw(t, "java/lang/NullPointerException");
        base = reinterpret_cast<u8*>(o) + vm.FieldOffset(f);
    }
    bool put = refKind == PutField || refKind == PutStatic;
    u64 v = put ? av.back() : 0;
    switch (f->type) {
    case BasicType::Boolean: case BasicType::Byte:
        if (put) *base = u8(v); else return RetInt(i8(*base));
        break;
    case BasicType::Char:
        if (put) std::memcpy(base, &v, 2); else { u16 x; std::memcpy(&x, base, 2); return u64(x); }
        break;
    case BasicType::Short:
        if (put) std::memcpy(base, &v, 2); else { i16 x; std::memcpy(&x, base, 2); return RetInt(x); }
        break;
    case BasicType::Int: case BasicType::Float:
        if (put) std::memcpy(base, &v, 4); else { u32 x; std::memcpy(&x, base, 4); return f->type == BasicType::Int ? RetInt(i32(x)) : u64(x); }
        break;
    default:
        if (put) std::memcpy(base, &v, 8); else { u64 x; std::memcpy(&x, base, 8); return x; }
        break;
    }
    return 0;
}

// linkToStatic and friends: the last argument names the method.
u64 LinkTo(VmThread& t, std::string_view name, std::vector<u64>& av) {
    if (name == "linkToNative")
        return LinkToNative(t, av);
    Object* member = reinterpret_cast<Object*>(av.back());
    av.pop_back();
    JMethod* m = MemberMethod(t, member);
    if (!m)
        return t.exception ? 0 : Throw(t, "java/lang/InternalError", "unresolved linkTo member");
    i32 kind = name == "linkToStatic" ? InvokeStatic : name == "linkToSpecial" ? InvokeSpecial : InvokeVirtual;
    return CallMethod(t, m, kind, av);
}

u64 CallMethod(VmThread& t, JMethod* m, i32 refKind, std::vector<u64>& av) {
    Vm& vm = V(t);
    if (m->signaturePolymorphic && vm.Sym().Str(m->owner->name) == MH) {
        std::string_view name = vm.Sym().Str(m->name);
        if (name.starts_with("linkTo"))
            return LinkTo(t, name, av);
        // invokeBasic, and invokeExact inside a form, whose types already match.
        return ExecuteForm(t, reinterpret_cast<Object*>(av[0]), av.data(), u32(av.size()));
    }
    if (refKind == NewInvokeSpecial) {
        RClass* c = vm.Class(m->owner);
        if (!vm.Initialize(t, c))
            return 0;
        RootScope roots(t);
        Object* o = roots(vm.New(t, c));
        if (!o)
            return 0;
        av.insert(av.begin(), Ret(o));
        vm.Call(t, m, av.data(), u32(av.size()));
        return t.exception ? 0 : Ret(o);
    }
    if (m->IsStatic()) {
        if (!vm.Initialize(t, vm.Class(m->owner)))
            return 0;
    } else {
        auto* receiver = reinterpret_cast<Object*>(av.empty() ? 0 : av[0]);
        if (!receiver)
            return Throw(t, "java/lang/NullPointerException");
        if ((refKind == InvokeVirtual || refKind == InvokeInterface) && !m->IsPrivate())
            m = vm.Dispatch(receiver->klass, m);
    }
    return vm.Call(t, m, av.data(), u32(av.size()));
}

u64 ExecuteForm(VmThread& t, Object* mh, const u64* args, u32 argc) {
    Vm& vm = V(t);
    if (!mh)
        return Throw(t, "java/lang/NullPointerException");
    Object* form = mh->At<Object*>(Off(t, MH, "form"));
    auto* names = form->At<Array*>(Off(t, LF, "names"));
    i32 arity = form->At<i32>(Off(t, LF, "arity"));
    i32 result = form->At<i32>(Off(t, LF, "result"));
    if (i32(argc) != arity)
        return Throw(t, "java/lang/InternalError", std::format("lambda form arity {} called with {}", arity, argc));
    static RClass* nameClass = vm.Class(LFName);
    u32 typeOff = Off(t, LFName, "type"), functionOff = Off(t, LFName, "function"),
        argumentsOff = Off(t, LFName, "arguments"), indexOff = Off(t, LFName, "index");
    u32 btCharOff = Off(t, "java/lang/invoke/LambdaForm$BasicType", "btChar");
    u32 memberOff = Off(t, NF, "member"), resolvedOff = Off(t, NF, "resolvedHandle");
    RootScope roots(t);
    roots(mh);
    std::vector<u64> values(usize(names->length), 0);
    for (i32 i = 0; i < arity; ++i) {
        values[i] = args[i];
        Object* n = names->Elements<Object*>()[i];
        if (n->At<Object*>(typeOff)->At<u16>(btCharOff) == 'L' && args[i])
            roots(reinterpret_cast<Object*>(args[i]));
    }
    for (i32 i = arity; i < names->length; ++i) {
        Object* n = names->Elements<Object*>()[i];
        Object* fn = n->At<Object*>(functionOff);
        auto* arguments = n->At<Array*>(argumentsOff);
        char type = char(n->At<Object*>(typeOff)->At<u16>(btCharOff));
        Object* member = fn ? fn->At<Object*>(memberOff) : nullptr;
        Object* resolved = fn ? fn->At<Object*>(resolvedOff) : nullptr;
        JField* field = member ? MemberFieldOrNull(t, member) : nullptr;
        JMethod* m = member && !field ? MemberMethod(t, member) : nullptr;
        if (t.exception)
            return 0;
        i32 kind = member ? MemberKind(t, member) : 0;
        // The basic types of the callee's parameters, needed only to unbox constant arguments.
        std::vector<char> params;
        bool paramsKnown = false;
        auto paramChar = [&](usize j) -> char {
            if (!paramsKnown) {
                paramsKnown = true;
                std::string desc;
                if (m && !m->signaturePolymorphic) {
                    if (!m->IsStatic() && kind != NewInvokeSpecial)
                        params.push_back('L');
                } 
                if (m && !m->signaturePolymorphic) {
                    desc = std::string(vm.Sym().Str(m->desc));
                } else {
                    JMethod* mt = vm.Method(NF, "methodType", "()Ljava/lang/invoke/MethodType;");
                    JMethod* toDesc =
                        vm.Method("java/lang/invoke/MethodType", "toMethodDescriptorString", "()Ljava/lang/String;");
                    auto* type = reinterpret_cast<Object*>(vm.Call(t, mt, {Ret(fn)}));
                    auto* s = t.exception ? nullptr : reinterpret_cast<Object*>(vm.Call(t, toDesc, {Ret(type)}));
                    if (s)
                        desc = vm.StringUtf8(s);
                }
                for (char c : ParamChars(desc))
                    params.push_back(c);
            }
            return j < params.size() ? params[j] : 'L';
        };
        std::vector<u64> av(usize(arguments->length));
        for (i32 j = 0; j < arguments->length; ++j) {
            Object* a = arguments->Elements<Object*>()[j];
            if (a && a->klass == nameClass)
                av[j] = values[a->At<i16>(indexOff)];
            else
                av[j] = Unbox(t, a, paramChar(usize(j)));
            if (t.exception)
                return 0;
        }
        u64 r;
        if (field) {
            r = AccessField(t, field, kind, av);
        } else if (m) {
            r = CallMethod(t, m, kind, av);
        } else if (resolved) {
            av.insert(av.begin(), Ret(resolved));
            r = ExecuteForm(t, resolved, av.data(), u32(av.size()));
        } else {
        {
            JMethod* str = vm.Method("java/lang/Object", "toString", "()Ljava/lang/String;");
            auto* text = reinterpret_cast<Object*>(vm.Call(t, vm.Dispatch(form->klass, str), {Ret(form)}));
            return Throw(t, "java/lang/InternalError",
                         std::format("lambda form name {} without a function: {}", i, text ? vm.StringUtf8(text) : "?"));
        }
        }
        if (t.exception)
            return 0;
        values[i] = type == 'V' ? 0 : r;
        if (type == 'L' && r)
            roots(reinterpret_cast<Object*>(r));
    }
    return result < 0 ? 0 : values[result];
}

Object* CallSiteType(VmThread& t, Symbol callDesc) {
    Vm& vm = V(t);
    JMethod* from = vm.Method("java/lang/invoke/MethodType", "fromMethodDescriptorString",
                              "(Ljava/lang/String;Ljava/lang/ClassLoader;)Ljava/lang/invoke/MethodType;");
    RootScope roots(t);
    Object* desc = roots(Str(t, vm.Sym().Str(callDesc)));
    auto* type = reinterpret_cast<Object*>(vm.Call(t, from, {Ret(desc), Ret(vm.SystemLoader())}));
    return t.exception ? nullptr : type;
}

constexpr std::string_view SpeciesPrefix = "java/lang/invoke/BoundMethodHandle$Species_";

u32 ValueSize(char t) { return t == 'I' || t == 'F' ? 4 : 8; }

// Stores the bound values of a species object from consecutive arguments.
bool StoreBound(VmThread& t, Object* o, RClass* c, std::string_view types, const u64* values) {
    Vm& vm = V(t);
    for (usize i = 0; i < types.size(); ++i) {
        JField* f = vm.FindField(c->jc, std::format("arg{}{}", types[i], i));
        if (!f) {
            Throw(t, "java/lang/InternalError", "species field");
            return false;
        }
        std::memcpy(reinterpret_cast<u8*>(o) + vm.FieldOffset(f), &values[i], ValueSize(types[i]));
    }
    return true;
}

u64 LoadBound(VmThread& t, Object* o, RClass* c, char type, usize i) {
    Vm& vm = V(t);
    JField* f = vm.FindField(c->jc, std::format("arg{}{}", type, i));
    u64 v = 0;
    std::memcpy(&v, reinterpret_cast<u8*>(o) + vm.FieldOffset(f), ValueSize(type));
    if (type == 'I')
        v = RetInt(i32(u32(v)));
    return v;
}

u64 SpeciesBytesNative(VmThread& t, const u64* a) {
    Vm& vm = V(t);
    std::string name = vm.StringUtf8(ArgRef(a, 1));
    std::replace(name.begin(), name.end(), '.', '/');
    if (!name.starts_with(SpeciesPrefix))
        return Throw(t, "java/lang/InternalError", "no generator for " + name);
    std::vector<u8> bytes = SpeciesBytes(std::string_view(name).substr(SpeciesPrefix.size()));
    Array* arr = vm.NewArray(t, vm.wk.byteArray, i32(bytes.size()));
    if (arr)
        std::memcpy(arr->Data(), bytes.data(), bytes.size());
    return Ret(arr);
}

} // namespace

bool Natives::CallSpun(VmThread& t, JMethod* m, const u64* args, u32 argc, u64& result) {
    Vm& vm = V(t);
    std::string_view owner = vm.Sym().Str(m->owner->name);
    if (!owner.starts_with(SpeciesPrefix))
        return false;
    std::string_view types = owner.substr(SpeciesPrefix.size());
    std::string_view name = vm.Sym().Str(m->name);
    RClass* c = vm.Class(m->owner);
    result = 0;
    RootScope roots(t);
    if (name == "make" || name == "<init>") {
        Object* o;
        const u64* rest;
        if (name == "make") {
            if (!vm.Initialize(t, c))
                return true;
            o = roots(vm.New(t, c));
            if (!o)
                return true;
            rest = args;
        } else {
            o = roots(ArgRef(args, 0));
            rest = args + 1;
        }
        JMethod* init = vm.Method("java/lang/invoke/BoundMethodHandle", "<init>",
                                  "(Ljava/lang/invoke/MethodType;Ljava/lang/invoke/LambdaForm;)V");
        if (!StoreBound(t, o, c, types, rest + 2))
            return true;
        vm.Call(t, init, {Ret(o), rest[0], rest[1]});
        if (!t.exception && name == "make")
            result = Ret(o);
        return true;
    }
    JField* sdField = vm.FindField(c->jc, "BMH_SPECIES");
    if (!vm.Initialize(t, c))
        return true;
    Object* sd = *reinterpret_cast<Object**>(vm.StaticAddress(sdField));
    if (name == "speciesData") {
        result = Ret(sd);
        return true;
    }
    // copyWith and copyWithExtendX: the species' transform helper, called on mt, lf, the bound values and the new one.
    i32 which = name == "copyWith" ? 5 : i32(std::string_view("LIJFD").find(name.back()));
    if (!name.starts_with("copyWith") || which < 0) {
        Throw(t, "java/lang/InternalError", std::format("species method {}", name));
        return true;
    }
    roots(sd);
    Object* self = roots(ArgRef(args, 0));
    JMethod* helperOf = vm.Method("java/lang/invoke/ClassSpecializer$SpeciesData", "transformHelper",
                                  "(I)Ljava/lang/invoke/MethodHandle;");
    auto* helper = reinterpret_cast<Object*>(vm.Call(t, vm.Dispatch(sd->klass, helperOf), {Ret(sd), u64(which)}));
    if (t.exception)
        return true;
    roots(helper);
    std::vector<u64> av{Ret(helper), args[1], args[2]};
    for (usize i = 0; i < types.size(); ++i)
        av.push_back(LoadBound(t, self, c, types[i], i));
    if (which < 5)
        av.push_back(args[3]);
    (void)argc;
    result = ExecuteForm(t, helper, av.data(), u32(av.size()));
    return true;
}

Object* MethodTypeOf(VmThread& t, Symbol callDesc) { return CallSiteType(t, callDesc); }

u64 InvokeMethodHandle(VmThread& t, std::string_view name, Symbol callDesc, const u64* args, u32 argc) {
    Vm& vm = V(t);
    if (u64 r; (name == "invokeExact" || name == "invoke") && argc &&
               TryFastDowncall(t, ArgRef(args, 0), callDesc, args, argc, r))
        return r;
    if (name == "invokeBasic")
        return ExecuteForm(t, ArgRef(args, 0), args, argc);
    std::vector<u64> av(args, args + argc);
    if (name.starts_with("linkTo"))
        return LinkTo(t, name, av);
    Object* mh = ArgRef(args, 0);
    if (!mh)
        return Throw(t, "java/lang/NullPointerException");
    RootScope roots(t);
    Object* want = roots(CallSiteType(t, callDesc));
    if (!want)
        return 0;
    Object* have = mh->At<Object*>(Off(t, MH, "type"));
    if (have != want) {
        if (name == "invokeExact") {
            JMethod* wmte = vm.Method("java/lang/invoke/Invokers", "newWrongMethodTypeException",
                                      "(Ljava/lang/invoke/MethodType;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/WrongMethodTypeException;");
            auto* e = reinterpret_cast<Object*>(vm.Call(t, wmte, {Ret(have), Ret(want)}));
            if (!t.exception)
                t.exception = e;
            return 0;
        }
        JMethod* asType = vm.Method(MH, "asType", "(Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/MethodHandle;");
        mh = roots(reinterpret_cast<Object*>(vm.Call(t, asType, {Ret(mh), Ret(want)})));
        if (t.exception)
            return 0;
        av[0] = Ret(mh);
    }
    return ExecuteForm(t, mh, av.data(), argc);
}

void RegisterInvokeNatives(Natives& n) {
    // Forms are interpreted (see ExecuteForm), never compiled to bytecode.
    n.Register(LF, "compileToBytecode", "()V", [](VmThread&, const u64*) -> u64 { return 0; });
    n.Register(LF, "prepare", "()V", [](VmThread&, const u64*) -> u64 { return 0; });
    n.Register("java/lang/invoke/ClassSpecializer$Factory", "generateConcreteSpeciesCodeFile", "", SpeciesBytesNative);
    constexpr std::string_view M = "java/lang/invoke/MethodHandleNatives";
    n.Register(M, "resolve", "", Resolve);
    n.Register(M, "init", "", Init);
    n.Register(M, "expand", "", Expand);
    n.Register(M, "objectFieldOffset", "", ObjectFieldOffset);
    n.Register(M, "staticFieldOffset", "", StaticFieldOffset);
    n.Register(M, "staticFieldBase", "", StaticFieldBase);
    n.Register(M, "getMemberVMInfo", "", GetMemberVMInfo);
    n.Register(M, "setCallSiteTargetNormal", "", SetCallSiteTarget);
    n.Register(M, "setCallSiteTargetVolatile", "", SetCallSiteTarget);
    n.Register(M, "copyOutBootstrapArguments", "", CopyOutBootstrapArguments);
}

} // namespace Rift::Runtime
