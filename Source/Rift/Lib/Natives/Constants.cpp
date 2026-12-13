#include "Rift/ClassFile/ClassFile.h"
#include "Rift/Lib/Natives/Support.h"

#include <map>

namespace Rift::Runtime {

// Loadable constants that classes defined at run time keep: the ahead of time build rewrites the ones of classes it
// sees. Method types, method handles and dynamic constants resolve through the class library's own linkage, once per
// class and constant pool entry.

namespace {

constexpr std::string_view Mhn = "java/lang/invoke/MethodHandleNatives";

std::map<std::pair<JClass*, u32>, u64>& Resolved() {
    static std::map<std::pair<JClass*, u32>, u64> resolved;
    return resolved;
}

const ConstantPool& PoolOf(JClass* c) { return c->file->pool; }

Object* MirrorOfClass(VmThread& t, JClass* c) { return c ? V(t).Mirror(t, V(t).Class(c)) : nullptr; }

Object* ClassNamed(VmThread& t, std::string_view name) {
    Vm& vm = V(t);
    JClass* c = name.starts_with('[') ? vm.U().FromDescriptor(name) : vm.U().Lookup(name);
    if (!c) {
        Throw(t, "java/lang/NoClassDefFoundError", std::string(name));
        return nullptr;
    }
    return MirrorOfClass(t, c);
}

// The class a field descriptor names, primitive classes included.
Object* ClassOfDescriptor(VmThread& t, std::string_view desc) {
    Vm& vm = V(t);
    static constexpr std::pair<char, BasicType> Prims[] = {
        {'Z', BasicType::Boolean}, {'B', BasicType::Byte}, {'C', BasicType::Char},  {'S', BasicType::Short},
        {'I', BasicType::Int},     {'J', BasicType::Long}, {'F', BasicType::Float}, {'D', BasicType::Double},
        {'V', BasicType::Void}};
    if (desc.size() == 1)
        for (auto [c, b] : Prims)
            if (desc[0] == c)
                return vm.Mirror(t, vm.PrimitiveClass(b));
    if (desc.starts_with('L') && desc.ends_with(';'))
        return ClassNamed(t, desc.substr(1, desc.size() - 2));
    return ClassNamed(t, desc);
}

Object* Box(VmThread& t, std::string_view cls, std::string_view desc, u64 raw) {
    Vm& vm = V(t);
    return reinterpret_cast<Object*>(vm.Call(t, vm.Method(cls, "valueOf", desc), {raw}));
}

Object* ResolveHandle(VmThread& t, JClass* owner, u16 index);
Object* ResolveDynamic(VmThread& t, JClass* owner, u16 index);

// A bootstrap method argument, boxed.
Object* ResolveArgument(VmThread& t, JClass* owner, u16 index) {
    Vm& vm = V(t);
    const ConstantPool& cp = PoolOf(owner);
    switch (cp.Tag(index)) {
    case CpTag::Integer:
        return Box(t, "java/lang/Integer", "(I)Ljava/lang/Integer;", RetInt(cp.Int(index)));
    case CpTag::Long:
        return Box(t, "java/lang/Long", "(J)Ljava/lang/Long;", u64(cp.Long(index)));
    case CpTag::Float:
        return Box(t, "java/lang/Float", "(F)Ljava/lang/Float;", std::bit_cast<u32>(cp.Float(index)));
    case CpTag::Double:
        return Box(t, "java/lang/Double", "(D)Ljava/lang/Double;", std::bit_cast<u64>(cp.Double(index)));
    case CpTag::String:
        return vm.Intern(t, Str(t, vm.Sym().Str(cp.String(index))));
    case CpTag::Class:
        return ClassNamed(t, vm.Sym().Str(cp.ClassName(index)));
    case CpTag::MethodType:
        return MethodTypeOf(t, cp.MethodType(index));
    case CpTag::MethodHandle:
        return ResolveHandle(t, owner, index);
    case CpTag::Dynamic:
        return ResolveDynamic(t, owner, index);
    default:
        Throw(t, "java/lang/ClassFormatError", std::format("bootstrap argument {} is not loadable", index));
        return nullptr;
    }
}

Object* ResolveHandle(VmThread& t, JClass* owner, u16 index) {
    Vm& vm = V(t);
    auto key = std::make_pair(owner, u32(index));
    if (auto it = Resolved().find(key); it != Resolved().end())
        return reinterpret_cast<Object*>(it->second);
    const ConstantPool& cp = PoolOf(owner);
    Rift::RefKind kind;
    u16 ref;
    MemberRef member;
    if (!cp.MethodHandle(index, kind, ref) || !cp.Member(ref, member)) {
        Throw(t, "java/lang/ClassFormatError", "bad method handle constant");
        return nullptr;
    }
    RootScope roots(t);
    Object* caller = roots(MirrorOfClass(t, owner));
    Object* defc = roots(ClassNamed(t, vm.Sym().Str(member.owner)));
    if (t.exception)
        return nullptr;
    Object* name = roots(vm.Intern(t, Str(t, vm.Sym().Str(member.name))));
    Object* type = u8(kind) <= u8(Rift::RefKind::PutStatic) ? ClassOfDescriptor(t, vm.Sym().Str(member.desc))
                                                     : MethodTypeOf(t, member.desc);
    if (t.exception)
        return nullptr;
    roots(type);
    auto* mh = reinterpret_cast<Object*>(vm.Call(
        t,
        vm.Method(Mhn, "linkMethodHandleConstant",
                  "(Ljava/lang/Class;ILjava/lang/Class;Ljava/lang/String;Ljava/lang/Object;)Ljava/lang/invoke/MethodHandle;"),
        {Ret(caller), u64(u8(kind)), Ret(defc), Ret(name), Ret(type)}));
    if (t.exception)
        return nullptr;
    vm.Native().GlobalRefs().push_back(mh);
    Resolved()[key] = Ret(mh);
    return mh;
}

// A dynamic constant, boxed when its type is primitive.
Object* ResolveDynamic(VmThread& t, JClass* owner, u16 index) {
    Vm& vm = V(t);
    auto key = std::make_pair(owner, u32(index));
    if (auto it = Resolved().find(key); it != Resolved().end())
        return reinterpret_cast<Object*>(it->second);
    const ConstantPool& cp = PoolOf(owner);
    u16 bootstrap;
    Symbol name, desc;
    if (!cp.Dynamic(index, bootstrap, name, desc) || bootstrap >= owner->file->bootstrapMethods.size()) {
        Throw(t, "java/lang/ClassFormatError", "bad dynamic constant");
        return nullptr;
    }
    const BootstrapMethod& bm = owner->file->bootstrapMethods[bootstrap];
    RootScope roots(t);
    Object* caller = roots(MirrorOfClass(t, owner));
    Object* bsm = roots(ResolveHandle(t, owner, bm.handle));
    if (!bsm)
        return nullptr;
    Object* nameStr = roots(vm.Intern(t, Str(t, vm.Sym().Str(name))));
    Object* type = roots(ClassOfDescriptor(t, vm.Sym().Str(desc)));
    if (t.exception)
        return nullptr;
    auto* args = static_cast<Array*>(roots(vm.NewArray(t, vm.wk.objectArray, i32(bm.arguments.size()))));
    if (!args)
        return nullptr;
    for (usize i = 0; i < bm.arguments.size(); ++i) {
        Object* arg = ResolveArgument(t, owner, bm.arguments[i]);
        if (t.exception)
            return nullptr;
        args->Elements<Object*>()[i] = arg;
    }
    auto* value = reinterpret_cast<Object*>(vm.Call(
        t,
        vm.Method(Mhn, "linkDynamicConstant",
                  "(Ljava/lang/Object;Ljava/lang/Object;Ljava/lang/Object;Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"),
        {Ret(caller), Ret(bsm), Ret(nameStr), Ret(type), Ret(args)}));
    if (t.exception)
        return nullptr;
    if (value)
        vm.Native().GlobalRefs().push_back(value);
    Resolved()[key] = Ret(value);
    return value;
}

// The raw value of a boxed primitive of descriptor desc.
u64 Unbox(VmThread& t, Object* box, char desc) {
    if (!box)
        return Throw(t, "java/lang/NullPointerException", "dynamic constant of a primitive type is null");
    switch (desc) {
    case 'Z': return box->At<u8>(Off(t, "java/lang/Boolean", "value"));
    case 'B': return RetInt(box->At<i8>(Off(t, "java/lang/Byte", "value")));
    case 'C': return box->At<u16>(Off(t, "java/lang/Character", "value"));
    case 'S': return RetInt(box->At<i16>(Off(t, "java/lang/Short", "value")));
    case 'I': return RetInt(box->At<i32>(Off(t, "java/lang/Integer", "value")));
    case 'J': return u64(box->At<i64>(Off(t, "java/lang/Long", "value")));
    case 'F': return box->At<u32>(Off(t, "java/lang/Float", "value"));
    case 'D': return box->At<u64>(Off(t, "java/lang/Double", "value"));
    default: return Ret(box);
    }
}

} // namespace

u64 Natives::ResolveConstant(VmThread& t, JMethod* m, HIR::Op op, u64 aux) {
    JClass* owner = m->owner;
    switch (op) {
    case HIR::Op::ConstMethodType: {
        auto key = std::make_pair(static_cast<JClass*>(nullptr), u32(aux));
        if (auto it = Resolved().find(key); it != Resolved().end())
            return it->second;
        Object* type = MethodTypeOf(t, Symbol{u32(aux)});
        if (!type)
            return 0;
        m_globalRefs.push_back(type);
        Resolved()[key] = Ret(type);
        return Ret(type);
    }
    case HIR::Op::ConstMethodHandle:
        return Ret(ResolveHandle(t, owner, u16(aux)));
    case HIR::Op::ConstDynamic: {
        Object* value = ResolveDynamic(t, owner, u16(aux));
        if (t.exception)
            return 0;
        u16 bootstrap;
        Symbol name, desc;
        PoolOf(owner).Dynamic(u16(aux), bootstrap, name, desc);
        std::string_view d = m_vm.Sym().Str(desc);
        return d.size() == 1 ? Unbox(t, value, d[0]) : Ret(value);
    }
    default:
        m_vm.Throw(t, "java/lang/InternalError", "not a loadable constant");
        return 0;
    }
}

} // namespace Rift::Runtime
