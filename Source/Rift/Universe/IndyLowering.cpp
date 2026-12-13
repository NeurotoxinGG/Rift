#include "Rift/Universe/IndyLowering.h"

#include "Rift/ClassFile/ClassPath.h"
#include "Rift/ClassFile/ClassWriter.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <format>
#include <optional>

namespace Rift {

namespace {

constexpr u16 SyntheticFinal = AccPublic | AccFinal | AccSuper | AccSynthetic;
constexpr int FlagSerializable = 1, FlagMarkers = 2, FlagBridges = 4;

struct Site {
    Universe& u;
    JClass* caller;
    const ConstantPool& pool;
    const BootstrapMethod& bsm;
    std::string_view name;
    std::string_view desc;
    std::string& error;

    std::string_view Str(Symbol s) const { return u.Symbols().Str(s); }
    u32 ArgCount() const { return u32(bsm.arguments.size()); }
    u16 Arg(u32 i) const { return bsm.arguments[i]; }
    CpTag ArgTag(u32 i) const { return pool.Tag(Arg(i)); }
    bool Fail(std::string msg) {
        error = std::move(msg);
        return false;
    }
};

std::vector<TypeDesc> Params(std::string_view desc) {
    std::vector<TypeDesc> out;
    MethodDescIterator it(desc);
    TypeDesc t;
    while (it.Next(t))
        out.push_back(t);
    return out;
}

u16 SlotsOf(const std::vector<TypeDesc>& params) {
    u16 n = 0;
    for (const TypeDesc& t : params)
        n += u16(SlotCount(t.type));
    return n;
}

TypeDesc ObjectDesc(std::string_view text) {
    TypeDesc t;
    t.type = text.starts_with('[') ? BasicType::Array : BasicType::Object;
    t.text = text;
    return t;
}

std::string_view AppendDesc(const TypeDesc& t) {
    switch (t.type) {
    case BasicType::Boolean:
        return "(Z)Ljava/lang/StringBuilder;";
    case BasicType::Char:
        return "(C)Ljava/lang/StringBuilder;";
    case BasicType::Byte:
    case BasicType::Short:
    case BasicType::Int:
        return "(I)Ljava/lang/StringBuilder;";
    case BasicType::Long:
        return "(J)Ljava/lang/StringBuilder;";
    case BasicType::Float:
        return "(F)Ljava/lang/StringBuilder;";
    case BasicType::Double:
        return "(D)Ljava/lang/StringBuilder;";
    default:
        return t.text == "Ljava/lang/String;" ? "(Ljava/lang/String;)Ljava/lang/StringBuilder;"
                                               : "(Ljava/lang/Object;)Ljava/lang/StringBuilder;";
    }
}

class Lowering {
public:
    Lowering(Site& s, std::string className) : m_s(s), m_name(std::move(className)) {}

    bool Lambda(bool alt);
    bool Concat(bool withRecipe);
    bool ObjectMethods();
    bool Switch(bool enumSwitch);

    const std::string& ClassName() const { return m_name; }
    std::string_view MethodName() const { return m_method; }
    std::vector<u8> Bytes() { return m_writer->Finish(); }

private:
    void Begin(std::string_view super) { m_writer = std::make_unique<ClassWriter>(m_name, super, SyntheticFinal); }
    void PrivateConstructor();
    bool EmitBridge(std::string_view methodDesc, const TypeDesc& implOwner, RefKind kind, const MemberRef& impl,
                    std::string_view instantiated, const std::vector<TypeDesc>& captured);
    void Append(CodeWriter& c, const TypeDesc& t) {
        c.Invoke(Bc::InvokeVirtual, "java/lang/StringBuilder", "append", AppendDesc(t));
    }
    void AppendLiteral(CodeWriter& c, std::string_view s) {
        if (s.empty())
            return;
        c.PushString(s);
        c.Invoke(Bc::InvokeVirtual, "java/lang/StringBuilder", "append",
                 "(Ljava/lang/String;)Ljava/lang/StringBuilder;");
    }

    Site& m_s;
    std::string m_name;
    std::string_view m_method = "invoke";
    std::unique_ptr<ClassWriter> m_writer;
};

void Lowering::PrivateConstructor() {
    CodeWriter& c = m_writer->BeginMethod(AccPrivate, "<init>", "()V");
    c.Load(BasicType::Object, 0);
    c.Invoke(Bc::InvokeSpecial, "java/lang/Object", "<init>", "()V");
    c.Return(BasicType::Void);
    m_writer->EndMethod(1);
}

bool Lowering::EmitBridge(std::string_view methodDesc, const TypeDesc& implOwner, RefKind kind, const MemberRef& impl,
                          std::string_view instantiated, const std::vector<TypeDesc>& captured) {
    std::vector<TypeDesc> params = Params(methodDesc);
    std::vector<TypeDesc> inst = Params(instantiated);
    std::vector<TypeDesc> implParams = Params(m_s.Str(impl.desc));
    std::string_view implDesc = m_s.Str(impl.desc);
    if (inst.size() != params.size())
        return m_s.Fail("lambda arity mismatch");
    bool hasReceiver = kind == RefKind::InvokeVirtual || kind == RefKind::InvokeInterface ||
                       kind == RefKind::InvokeSpecial;
    std::vector<TypeDesc> targets;
    if (hasReceiver)
        targets.push_back(implOwner);
    targets.insert(targets.end(), implParams.begin(), implParams.end());
    if (targets.size() != captured.size() + params.size())
        return m_s.Fail("lambda implementation arity mismatch");
    CodeWriter& c = m_writer->BeginMethod(AccPublic, m_s.name, methodDesc);
    std::string_view owner = m_s.Str(impl.owner);
    if (kind == RefKind::NewInvokeSpecial) {
        c.TypeOp(Bc::New, owner);
        c.Dup();
    }
    u32 t = 0;
    for (u32 i = 0; i < captured.size(); ++i, ++t) {
        c.Load(BasicType::Object, 0);
        c.Field(Bc::GetField, m_name, std::format("arg${}", i), captured[i].text);
        if (!c.Convert(captured[i], targets[t]))
            return m_s.Fail("unsupported lambda capture conversion");
    }
    u16 slot = 1;
    for (u32 i = 0; i < params.size(); ++i, ++t) {
        c.Load(params[i].type, slot);
        slot += u16(SlotCount(params[i].type));
        if (!c.Convert(params[i], inst[i]) || !c.Convert(inst[i], targets[t]))
            return m_s.Fail("unsupported lambda argument conversion");
    }
    switch (kind) {
    case RefKind::InvokeStatic:
        c.Invoke(Bc::InvokeStatic, owner, m_s.Str(impl.name), implDesc, impl.isInterface);
        break;
    case RefKind::InvokeVirtual:
        c.Invoke(Bc::InvokeVirtual, owner, m_s.Str(impl.name), implDesc);
        break;
    case RefKind::InvokeInterface:
        c.Invoke(Bc::InvokeInterface, owner, m_s.Str(impl.name), implDesc, true);
        break;
    case RefKind::InvokeSpecial:
    case RefKind::NewInvokeSpecial:
        c.Invoke(Bc::InvokeSpecial, owner, m_s.Str(impl.name), implDesc, impl.isInterface);
        break;
    default:
        return m_s.Fail("unsupported lambda implementation kind");
    }
    TypeDesc implRet = kind == RefKind::NewInvokeSpecial ? implOwner : MethodDescIterator(implDesc).Return();
    TypeDesc instRet = MethodDescIterator(instantiated).Return();
    TypeDesc ret = MethodDescIterator(methodDesc).Return();
    if (ret.type == BasicType::Void) {
        if (implRet.type != BasicType::Void)
            c.Pop(implRet.type);
    } else {
        if (instRet.type == BasicType::Void)
            instRet = ret;
        if (implRet.type == BasicType::Void)
            return m_s.Fail("lambda implementation returns void");
        if (!c.Convert(implRet, instRet) || !c.Convert(instRet, ret))
            return m_s.Fail("unsupported lambda return conversion");
    }
    c.Return(ret.type);
    m_writer->EndMethod(u16(1 + SlotsOf(params)));
    return true;
}

bool Lowering::Lambda(bool alt) {
    if (m_s.ArgCount() < 3 || m_s.ArgTag(0) != CpTag::MethodType || m_s.ArgTag(1) != CpTag::MethodHandle ||
        m_s.ArgTag(2) != CpTag::MethodType)
        return m_s.Fail("malformed lambda bootstrap arguments");
    std::string_view samDesc = m_s.Str(m_s.pool.MethodType(m_s.Arg(0)));
    std::string_view instDesc = m_s.Str(m_s.pool.MethodType(m_s.Arg(2)));
    RefKind kind;
    u16 ref;
    MemberRef impl;
    if (!m_s.pool.MethodHandle(m_s.Arg(1), kind, ref) || !m_s.pool.Member(ref, impl))
        return m_s.Fail("malformed lambda implementation handle");
    TypeDesc iface = MethodDescIterator(m_s.desc).Return();
    if (iface.type != BasicType::Object)
        return m_s.Fail("lambda site does not return an interface");
    std::vector<TypeDesc> captured = Params(m_s.desc);
    Begin("java/lang/Object");
    std::string_view ifaceName = iface.text.substr(1, iface.text.size() - 2);
    m_writer->AddInterface(ifaceName);
    std::vector<std::string_view> bridges;
    if (alt) {
        if (m_s.ArgCount() < 4 || m_s.ArgTag(3) != CpTag::Integer)
            return m_s.Fail("malformed altMetafactory flags");
        i32 flags = m_s.pool.Int(m_s.Arg(3));
        u32 a = 4;
        if (flags & FlagMarkers) {
            i32 n = a < m_s.ArgCount() ? m_s.pool.Int(m_s.Arg(a++)) : 0;
            for (i32 i = 0; i < n && a < m_s.ArgCount(); ++i)
                m_writer->AddInterface(m_s.Str(m_s.pool.ClassName(m_s.Arg(a++))));
        }
        if (flags & FlagBridges) {
            i32 n = a < m_s.ArgCount() ? m_s.pool.Int(m_s.Arg(a++)) : 0;
            for (i32 i = 0; i < n && a < m_s.ArgCount(); ++i)
                bridges.push_back(m_s.Str(m_s.pool.MethodType(m_s.Arg(a++))));
        }
        if (flags & FlagSerializable)
            m_writer->AddInterface("java/io/Serializable");
    }
    std::string ctorDesc = "(";
    for (u32 i = 0; i < captured.size(); ++i) {
        m_writer->AddField(AccPrivate | AccFinal, std::format("arg${}", i), captured[i].text);
        ctorDesc += captured[i].text;
    }
    ctorDesc += ")V";
    {
        CodeWriter& c = m_writer->BeginMethod(AccPrivate, "<init>", ctorDesc);
        c.Load(BasicType::Object, 0);
        c.Invoke(Bc::InvokeSpecial, "java/lang/Object", "<init>", "()V");
        u16 slot = 1;
        for (u32 i = 0; i < captured.size(); ++i) {
            c.Load(BasicType::Object, 0);
            c.Load(captured[i].type, slot);
            slot += u16(SlotCount(captured[i].type));
            c.Field(Bc::PutField, m_name, std::format("arg${}", i), captured[i].text);
        }
        c.Return(BasicType::Void);
        m_writer->EndMethod(slot);
    }
    {
        m_method = "create";
        CodeWriter& c = m_writer->BeginMethod(AccPublic | AccStatic, "create", m_s.desc);
        c.TypeOp(Bc::New, m_name);
        c.Dup();
        u16 slot = 0;
        for (const TypeDesc& t : captured) {
            c.Load(t.type, slot);
            slot += u16(SlotCount(t.type));
        }
        c.Invoke(Bc::InvokeSpecial, m_name, "<init>", ctorDesc);
        c.Return(BasicType::Object);
        m_writer->EndMethod(slot);
    }
    std::string ownerText = "L" + std::string(m_s.Str(impl.owner)) + ";";
    TypeDesc owner = ObjectDesc(ownerText);
    if (!EmitBridge(samDesc, owner, kind, impl, instDesc, captured))
        return false;
    for (std::string_view b : bridges)
        if (b != samDesc && !EmitBridge(b, owner, kind, impl, instDesc, captured))
            return false;
    return true;
}

bool Lowering::Concat(bool withRecipe) {
    std::vector<TypeDesc> params = Params(m_s.desc);
    std::string_view recipe;
    std::string implicit;
    if (withRecipe) {
        if (m_s.ArgCount() < 1 || m_s.ArgTag(0) != CpTag::String)
            return m_s.Fail("malformed concat recipe");
        recipe = m_s.Str(m_s.pool.String(m_s.Arg(0)));
    } else {
        implicit.assign(params.size(), '\1');
        recipe = implicit;
    }
    Begin("java/lang/Object");
    CodeWriter& c = m_writer->BeginMethod(AccPublic | AccStatic, "invoke", m_s.desc);
    c.TypeOp(Bc::New, "java/lang/StringBuilder");
    c.Dup();
    c.Invoke(Bc::InvokeSpecial, "java/lang/StringBuilder", "<init>", "()V");
    u32 arg = 0, constant = 1;
    u16 slot = 0;
    usize run = 0;
    for (usize i = 0; i <= recipe.size(); ++i) {
        if (i < recipe.size() && recipe[i] != '\1' && recipe[i] != '\2')
            continue;
        AppendLiteral(c, recipe.substr(run, i - run));
        run = i + 1;
        if (i == recipe.size())
            break;
        if (recipe[i] == '\1') {
            if (arg >= params.size())
                return m_s.Fail("concat recipe has too many arguments");
            c.Load(params[arg].type, slot);
            slot += u16(SlotCount(params[arg].type));
            Append(c, params[arg++]);
            continue;
        }
        if (constant >= m_s.ArgCount())
            return m_s.Fail("concat recipe has too many constants");
        u16 k = m_s.Arg(constant++);
        switch (m_s.pool.Tag(k)) {
        case CpTag::String:
            AppendLiteral(c, m_s.Str(m_s.pool.String(k)));
            break;
        case CpTag::Integer:
            c.PushInt(m_s.pool.Int(k));
            Append(c, {BasicType::Int, "I", 0});
            break;
        default:
            return m_s.Fail("unsupported concat constant");
        }
    }
    c.Invoke(Bc::InvokeVirtual, "java/lang/StringBuilder", "toString", "()Ljava/lang/String;");
    c.Return(BasicType::Object);
    m_writer->EndMethod(slot);
    PrivateConstructor();
    return true;
}

bool Lowering::ObjectMethods() {
    if (m_s.ArgCount() < 2 || m_s.ArgTag(0) != CpTag::Class || m_s.ArgTag(1) != CpTag::String)
        return m_s.Fail("malformed ObjectMethods bootstrap arguments");
    std::string_view record = m_s.Str(m_s.pool.ClassName(m_s.Arg(0)));
    std::string_view names = m_s.Str(m_s.pool.String(m_s.Arg(1)));
    std::vector<MemberRef> fields;
    for (u32 i = 2; i < m_s.ArgCount(); ++i) {
        RefKind kind;
        u16 ref;
        MemberRef f;
        if (!m_s.pool.MethodHandle(m_s.Arg(i), kind, ref) || kind != RefKind::GetField || !m_s.pool.Member(ref, f))
            return m_s.Fail("unsupported record component handle");
        fields.push_back(f);
    }
    Begin("java/lang/Object");
    CodeWriter& c = m_writer->BeginMethod(AccPublic | AccStatic, "invoke", m_s.desc);
    auto load = [&](u16 slot, const MemberRef& f) {
        c.Load(BasicType::Object, slot);
        c.Field(Bc::GetField, record, m_s.Str(f.name), m_s.Str(f.desc));
    };
    if (m_s.name == "hashCode") {
        c.PushInt(0);
        c.Store(BasicType::Int, 1);
        for (const MemberRef& f : fields) {
            TypeDesc t;
            ParseFieldDescriptor(m_s.Str(f.desc), t);
            c.Load(BasicType::Int, 1);
            c.PushInt(31);
            c.Op(Bc::IMul, -1);
            load(0, f);
            switch (t.type) {
            case BasicType::Boolean:
                c.Invoke(Bc::InvokeStatic, "java/lang/Boolean", "hashCode", "(Z)I");
                break;
            case BasicType::Long:
                c.Invoke(Bc::InvokeStatic, "java/lang/Long", "hashCode", "(J)I");
                break;
            case BasicType::Float:
                c.Invoke(Bc::InvokeStatic, "java/lang/Float", "hashCode", "(F)I");
                break;
            case BasicType::Double:
                c.Invoke(Bc::InvokeStatic, "java/lang/Double", "hashCode", "(D)I");
                break;
            case BasicType::Object:
            case BasicType::Array:
                c.Invoke(Bc::InvokeStatic, "java/util/Objects", "hashCode", "(Ljava/lang/Object;)I");
                break;
            default:
                break;
            }
            c.Op(Bc::IAdd, -1);
            c.Store(BasicType::Int, 1);
        }
        c.Load(BasicType::Int, 1);
        c.Return(BasicType::Int);
        m_writer->EndMethod(2);
    } else if (m_s.name == "equals") {
        auto notSame = c.NewLabel(), isRecord = c.NewLabel(), fail = c.NewLabel();
        c.Load(BasicType::Object, 0);
        c.Load(BasicType::Object, 1);
        c.Branch(Bc::IfACmpNe, notSame);
        c.PushInt(1);
        c.Return(BasicType::Int);
        c.Bind(notSame);
        c.Load(BasicType::Object, 1);
        c.TypeOp(Bc::InstanceOf, record);
        c.Branch(Bc::IfNe, isRecord);
        c.PushInt(0);
        c.Return(BasicType::Int);
        c.Bind(isRecord);
        c.Load(BasicType::Object, 1);
        c.TypeOp(Bc::CheckCast, record);
        c.Store(BasicType::Object, 2);
        for (const MemberRef& f : fields) {
            TypeDesc t;
            ParseFieldDescriptor(m_s.Str(f.desc), t);
            load(0, f);
            load(2, f);
            switch (t.type) {
            case BasicType::Long:
                c.Op(Bc::LCmp, -3);
                c.Branch(Bc::IfNe, fail);
                break;
            case BasicType::Float:
                c.Invoke(Bc::InvokeStatic, "java/lang/Float", "compare", "(FF)I");
                c.Branch(Bc::IfNe, fail);
                break;
            case BasicType::Double:
                c.Invoke(Bc::InvokeStatic, "java/lang/Double", "compare", "(DD)I");
                c.Branch(Bc::IfNe, fail);
                break;
            case BasicType::Object:
            case BasicType::Array:
                c.Invoke(Bc::InvokeStatic, "java/util/Objects", "equals", "(Ljava/lang/Object;Ljava/lang/Object;)Z");
                c.Branch(Bc::IfEq, fail);
                break;
            default:
                c.Branch(Bc::IfICmpNe, fail);
                break;
            }
        }
        c.PushInt(1);
        c.Return(BasicType::Int);
        c.Bind(fail);
        c.PushInt(0);
        c.Return(BasicType::Int);
        m_writer->EndMethod(3);
    } else if (m_s.name == "toString") {
        std::string_view simple = record.substr(record.find_last_of("/$") + 1);
        c.TypeOp(Bc::New, "java/lang/StringBuilder");
        c.Dup();
        c.Invoke(Bc::InvokeSpecial, "java/lang/StringBuilder", "<init>", "()V");
        AppendLiteral(c, std::string(simple) + "[");
        usize start = 0;
        for (usize i = 0; i < fields.size(); ++i) {
            usize end = names.find(';', start);
            std::string_view n = names.substr(start, end == std::string_view::npos ? names.npos : end - start);
            start = end + 1;
            AppendLiteral(c, std::string(i ? ", " : "") + std::string(n) + "=");
            TypeDesc t;
            ParseFieldDescriptor(m_s.Str(fields[i].desc), t);
            load(0, fields[i]);
            Append(c, t);
        }
        AppendLiteral(c, "]");
        c.Invoke(Bc::InvokeVirtual, "java/lang/StringBuilder", "toString", "()Ljava/lang/String;");
        c.Return(BasicType::Object);
        m_writer->EndMethod(1);
    } else {
        return m_s.Fail(std::format("unsupported ObjectMethods method {}", m_s.name));
    }
    PrivateConstructor();
    return true;
}

// The bootstrap method of a dynamic constant, as owner and name, with its static arguments.
bool DynamicBootstrap(const Site& s, u16 k, std::string_view& owner, std::string_view& name, Symbol& constName,
                      std::span<const u16>& args) {
    u16 bsmIndex;
    Symbol desc;
    const ClassFile* cf = s.caller->file;
    if (!s.pool.Dynamic(k, bsmIndex, constName, desc) || bsmIndex >= cf->bootstrapMethods.size())
        return false;
    const BootstrapMethod& bsm = cf->bootstrapMethods[bsmIndex];
    RefKind kind;
    u16 ref;
    MemberRef target;
    if (!s.pool.MethodHandle(bsm.handle, kind, ref) || !s.pool.Member(ref, target))
        return false;
    owner = s.Str(target.owner);
    name = s.Str(target.name);
    args = bsm.arguments;
    return true;
}

// The method a MethodHandle constant names.
bool HandleTarget(const Site& s, u16 k, std::string_view& owner, std::string_view& name) {
    RefKind kind;
    u16 ref;
    MemberRef target;
    if (s.pool.Tag(k) != CpTag::MethodHandle || !s.pool.MethodHandle(k, kind, ref) || !s.pool.Member(ref, target))
        return false;
    owner = s.Str(target.owner);
    name = s.Str(target.name);
    return true;
}

// A ClassDesc constant, ConstantBootstraps.invoke of ClassDesc.of(name): the internal class name.
std::optional<std::string> ClassDescConstant(const Site& s, u16 k) {
    std::string_view owner, name, hOwner, hName;
    Symbol constName;
    std::span<const u16> args;
    if (s.pool.Tag(k) != CpTag::Dynamic || !DynamicBootstrap(s, k, owner, name, constName, args) ||
        owner != "java/lang/invoke/ConstantBootstraps" || name != "invoke" || args.size() != 2 ||
        !HandleTarget(s, args[0], hOwner, hName) || hOwner != "java/lang/constant/ClassDesc" || hName != "of" ||
        s.pool.Tag(args[1]) != CpTag::String)
        return std::nullopt;
    std::string n(s.Str(s.pool.String(args[1])));
    std::replace(n.begin(), n.end(), '.', '/');
    return n;
}

char DescChar(BasicType t) {
    switch (t) {
    case BasicType::Boolean:
        return 'Z';
    case BasicType::Byte:
        return 'B';
    case BasicType::Char:
        return 'C';
    case BasicType::Short:
        return 'S';
    case BasicType::Int:
        return 'I';
    case BasicType::Long:
        return 'J';
    case BasicType::Float:
        return 'F';
    case BasicType::Double:
        return 'D';
    default:
        return 'L';
    }
}

const char* BoxName(char c) {
    switch (c) {
    case 'Z':
        return "java/lang/Boolean";
    case 'B':
        return "java/lang/Byte";
    case 'C':
        return "java/lang/Character";
    case 'S':
        return "java/lang/Short";
    case 'I':
        return "java/lang/Integer";
    case 'J':
        return "java/lang/Long";
    case 'F':
        return "java/lang/Float";
    default:
        return "java/lang/Double";
    }
}

const char* PrimitiveName(char c) {
    switch (c) {
    case 'B':
        return "Byte";
    case 'C':
        return "Char";
    case 'S':
        return "Short";
    case 'I':
        return "Int";
    case 'J':
        return "Long";
    case 'F':
        return "Float";
    default:
        return "Double";
    }
}

// How a value of primitive type from tests as a value of primitive type to (JLS 5.7.1): always, never, or by an
// ExactConversionsSupport check on the value, named in check.
enum class Exactness { Always, Never, Checked };
Exactness Exact(char from, char to, std::string& check) {
    if (from == to)
        return Exactness::Always;
    if (from == 'Z' || to == 'Z')
        return Exactness::Never;
    auto rank = [](char c) { return std::string_view("BSCIJFD").find(c); };
    // Widening conversions that never lose information.
    bool intLike = from == 'B' || from == 'S' || from == 'C' || from == 'I';
    if ((from == 'B' && (to == 'S' || to == 'I' || to == 'J' || to == 'F' || to == 'D')) ||
        ((from == 'S' || from == 'C') && (to == 'I' || to == 'J' || to == 'F' || to == 'D')) ||
        (from == 'I' && (to == 'J' || to == 'D')) || (from == 'F' && to == 'D'))
        return Exactness::Always;
    (void)rank;
    std::string src = intLike ? "Int" : PrimitiveName(from);
    check = "is" + src + "To" + PrimitiveName(to) + "Exact";
    return Exactness::Checked;
}

bool Lowering::Switch(bool enumSwitch) {
    Begin("java/lang/Object");
    CodeWriter& c = m_writer->BeginMethod(AccPublic | AccStatic, "invoke", m_s.desc);
    std::vector<TypeDesc> params = Params(m_s.desc);
    if (params.size() != 2)
        return m_s.Fail("bad switch bootstrap type");
    BasicType st = params[0].type;
    bool primitive = !IsReference(st);
    char sc = DescChar(st);
    bool intLike = sc == 'B' || sc == 'S' || sc == 'C' || sc == 'I' || sc == 'Z';
    u16 restart = u16(SlotCount(st));
    auto loadSelector = [&] { c.Load(primitive ? st : BasicType::Object, 0); };
    if (!primitive) {
        auto notNull = c.NewLabel();
        c.Load(BasicType::Object, 0);
        c.Branch(Bc::IfNonNull, notNull);
        c.PushInt(-1);
        c.Return(BasicType::Int);
        c.Bind(notNull);
    }
    // A boxed primitive constant label against a reference selector: the selector is that box holding the value.
    auto boxedConstant = [&](char type, auto pushAndCompare, CodeWriter::Label next) {
        c.Load(BasicType::Object, 0);
        c.TypeOp(Bc::InstanceOf, BoxName(type));
        c.Branch(Bc::IfEq, next);
        c.Load(BasicType::Object, 0);
        c.Unbox(type == 'J' ? BasicType::Long : type == 'F' ? BasicType::Float : type == 'D' ? BasicType::Double
                : type == 'Z' ? BasicType::Boolean : BasicType::Int,
                BoxName(type));
        pushAndCompare();
    };
    auto compareFloat = [&](bool isDouble, CodeWriter::Label next) {
        // Representation equivalence: compare is 0 for equal values, NaN with NaN, and tells 0.0 from -0.0.
        if (isDouble)
            c.Invoke(Bc::InvokeStatic, "java/lang/Double", "compare", "(DD)I");
        else
            c.Invoke(Bc::InvokeStatic, "java/lang/Float", "compare", "(FF)I");
        c.Branch(Bc::IfNe, next);
    };
    for (u32 i = 0; i < m_s.ArgCount(); ++i) {
        auto next = c.NewLabel();
        c.Load(BasicType::Int, restart);
        c.PushInt(i32(i));
        c.Branch(Bc::IfICmpGt, next);
        u16 k = m_s.Arg(i);
        switch (m_s.pool.Tag(k)) {
        case CpTag::Class: {
            std::string_view name = m_s.Str(m_s.pool.ClassName(k));
            loadSelector();
            if (primitive)
                c.Box(st);
            c.TypeOp(Bc::InstanceOf, name);
            c.Branch(Bc::IfEq, next);
            break;
        }
        case CpTag::String:
            if (primitive)
                return m_s.Fail("string label for a primitive switch");
            c.PushString(m_s.Str(m_s.pool.String(k)));
            c.Load(BasicType::Object, 0);
            if (enumSwitch)
                c.Invoke(Bc::InvokeVirtual, "java/lang/Enum", "name", "()Ljava/lang/String;");
            c.Invoke(Bc::InvokeVirtual, "java/lang/String", "equals", "(Ljava/lang/Object;)Z");
            c.Branch(Bc::IfEq, next);
            break;
        case CpTag::Integer: {
            i32 v = m_s.pool.Int(k);
            if (primitive) {
                loadSelector();
                if (intLike) {
                    c.PushInt(v);
                    c.Branch(Bc::IfICmpNe, next);
                } else if (sc == 'J') {
                    c.PushLong(v);
                    c.Op(Bc::LCmp, -3);
                    c.Branch(Bc::IfNe, next);
                } else {
                    if (sc == 'F')
                        c.PushFloat(f32(v));
                    else
                        c.PushDouble(f64(v));
                    compareFloat(sc == 'D', next);
                }
                break;
            }
            // As SwitchBootstraps: a Number or Character whose int value is the label.
            auto isNumber = c.NewLabel(), isChar = c.NewLabel(), compare = c.NewLabel();
            c.Load(BasicType::Object, 0);
            c.TypeOp(Bc::InstanceOf, "java/lang/Number");
            c.Branch(Bc::IfNe, isNumber);
            c.Load(BasicType::Object, 0);
            c.TypeOp(Bc::InstanceOf, "java/lang/Character");
            c.Branch(Bc::IfNe, isChar);
            c.Branch(Bc::Goto, next);
            c.Bind(isNumber);
            c.Load(BasicType::Object, 0);
            c.TypeOp(Bc::CheckCast, "java/lang/Number");
            c.Invoke(Bc::InvokeVirtual, "java/lang/Number", "intValue", "()I");
            c.Branch(Bc::Goto, compare);
            c.SetDepth(0);
            c.Bind(isChar);
            c.Load(BasicType::Object, 0);
            c.TypeOp(Bc::CheckCast, "java/lang/Character");
            c.Invoke(Bc::InvokeVirtual, "java/lang/Character", "charValue", "()C");
            c.Bind(compare);
            c.PushInt(v);
            c.Branch(Bc::IfICmpNe, next);
            break;
        }
        case CpTag::Long: {
            i64 v = m_s.pool.Long(k);
            auto cmp = [&] {
                c.PushLong(v);
                c.Op(Bc::LCmp, -3);
                c.Branch(Bc::IfNe, next);
            };
            if (primitive) {
                if (sc != 'J')
                    return m_s.Fail("long label for a non-long switch");
                loadSelector();
                cmp();
            } else {
                boxedConstant('J', cmp, next);
            }
            break;
        }
        case CpTag::Float:
        case CpTag::Double: {
            bool isDouble = m_s.pool.Tag(k) == CpTag::Double;
            auto cmp = [&] {
                if (isDouble)
                    c.PushDouble(m_s.pool.Double(k));
                else
                    c.PushFloat(m_s.pool.Float(k));
                compareFloat(isDouble, next);
            };
            if (primitive) {
                if (sc != (isDouble ? 'D' : 'F'))
                    return m_s.Fail("floating label of another type");
                loadSelector();
                cmp();
            } else {
                boxedConstant(isDouble ? 'D' : 'F', cmp, next);
            }
            break;
        }
        case CpTag::Dynamic: {
            std::string_view owner, name;
            Symbol constName;
            std::span<const u16> args;
            if (!DynamicBootstrap(m_s, k, owner, name, constName, args) || owner != "java/lang/invoke/ConstantBootstraps")
                return m_s.Fail("unsupported switch label constant");
            if (name == "primitiveClass") {
                // A primitive type pattern: the selector converts to the type without loss.
                char to = m_s.Str(constName)[0];
                if (!primitive) {
                    c.Load(BasicType::Object, 0);
                    c.TypeOp(Bc::InstanceOf, BoxName(to));
                    c.Branch(Bc::IfEq, next);
                    break;
                }
                std::string check;
                switch (Exact(sc, to, check)) {
                case Exactness::Always:
                    break;
                case Exactness::Never:
                    c.Branch(Bc::Goto, next);
                    break;
                case Exactness::Checked: {
                    BasicType arg = sc == 'J' ? BasicType::Long : sc == 'F' ? BasicType::Float
                                    : sc == 'D' ? BasicType::Double : BasicType::Int;
                    loadSelector();
                    std::string d = std::format("({})Z", sc == 'J' ? 'J' : sc == 'F' ? 'F' : sc == 'D' ? 'D' : 'I');
                    (void)arg;
                    c.Invoke(Bc::InvokeStatic, "java/lang/runtime/ExactConversionsSupport", check, d);
                    c.Branch(Bc::IfEq, next);
                    break;
                }
                }
                break;
            }
            // An enum constant, EnumDesc.of(classDesc, name): the selector is that constant.
            std::string_view hOwner, hName;
            if (name == "invoke" && args.size() == 3 && HandleTarget(m_s, args[0], hOwner, hName) &&
                hOwner == "java/lang/Enum$EnumDesc" && hName == "of" && m_s.pool.Tag(args[2]) == CpTag::String) {
                std::optional<std::string> cls = ClassDescConstant(m_s, args[1]);
                if (!cls || primitive)
                    return m_s.Fail("unsupported enum switch label");
                c.Load(BasicType::Object, 0);
                c.Field(Bc::GetStatic, *cls, m_s.Str(m_s.pool.String(args[2])), "L" + *cls + ";");
                c.Branch(Bc::IfACmpNe, next);
                break;
            }
            return m_s.Fail("unsupported switch label constant");
        }
        default:
            return m_s.Fail("unsupported switch label constant");
        }
        c.PushInt(i32(i));
        c.Return(BasicType::Int);
        c.Bind(next);
    }
    c.PushInt(i32(m_s.ArgCount()));
    c.Return(BasicType::Int);
    m_writer->EndMethod(u16(restart + 1));
    PrivateConstructor();
    return true;
}

} // namespace

JMethod* LowerInvokeDynamic(Universe& u, JClass* caller, u16 cpIndex, std::string& error) {
    const ClassFile* cf = caller->file;
    const ConstantPool& pool = cf->pool;
    u16 bsmIndex;
    Symbol name, desc;
    if (!pool.Dynamic(cpIndex, bsmIndex, name, desc) || bsmIndex >= cf->bootstrapMethods.size()) {
        error = "bad invokedynamic constant";
        return nullptr;
    }
    const BootstrapMethod& bsm = cf->bootstrapMethods[bsmIndex];
    RefKind kind;
    u16 ref;
    MemberRef target;
    if (!pool.MethodHandle(bsm.handle, kind, ref) || !pool.Member(ref, target)) {
        error = "bad bootstrap method handle";
        return nullptr;
    }
    SymbolTable& sym = u.Symbols();
    Site site{u, caller, pool, bsm, sym.Str(name), sym.Str(desc), error};
    std::string_view owner = sym.Str(target.owner), method = sym.Str(target.name);
    bool lambda = owner == "java/lang/invoke/LambdaMetafactory";
    std::string className = std::format("{}$${}${}", sym.Str(caller->name), lambda ? "Lambda" : "Indy", cpIndex);
    Lowering l(site, className);
    bool ok;
    if (lambda && (method == "metafactory" || method == "altMetafactory"))
        ok = l.Lambda(method == "altMetafactory");
    else if (owner == "java/lang/invoke/StringConcatFactory" &&
             (method == "makeConcatWithConstants" || method == "makeConcat"))
        ok = l.Concat(method == "makeConcatWithConstants");
    else if (owner == "java/lang/runtime/ObjectMethods" && method == "bootstrap")
        ok = l.ObjectMethods();
    else if (owner == "java/lang/runtime/SwitchBootstraps" && (method == "typeSwitch" || method == "enumSwitch"))
        ok = l.Switch(method == "enumSwitch");
    else {
        error = std::format("unsupported bootstrap {}.{}", owner, method);
        return nullptr;
    }
    if (!ok)
        return nullptr;
    JClass* c = u.DefineClass(l.Bytes(), error);
    if (!c)
        return nullptr;
    JMethod* m = c->DeclaredMethod(sym.Intern(l.MethodName()), desc);
    if (!m)
        error = "generated invokedynamic target missing";
    return m;
}

} // namespace Rift
