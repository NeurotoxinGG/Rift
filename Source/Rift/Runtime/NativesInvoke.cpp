#include "Rift/Runtime/NativeSupport.h"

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

void RegisterInvokeNatives(Natives& n) {
    constexpr std::string_view M = "java/lang/invoke/MethodHandleNatives";
    n.Register(M, "resolve", "", Resolve);
    n.Register(M, "init", "", Init);
    n.Register(M, "expand", "", Expand);
    n.Register(M, "objectFieldOffset", "", ObjectFieldOffset);
    n.Register(M, "staticFieldOffset", "", StaticFieldOffset);
    n.Register(M, "staticFieldBase", "", StaticFieldBase);
}

} // namespace Rift::Runtime
