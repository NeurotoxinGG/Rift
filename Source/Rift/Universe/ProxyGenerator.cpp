#include "Rift/Universe/ProxyGenerator.h"

#include "Rift/ClassFile/ClassWriter.h"
#include "Rift/ClassFile/Descriptor.h"
#include "Rift/Universe/Universe.h"

#include <format>
#include <functional>
#include <unordered_set>

namespace Rift {

namespace {

struct ProxyMethod {
    std::string_view name, desc;
    std::string_view owner; // where the Method object comes from
};

void CollectMethods(Universe& u, JClass* c, std::vector<ProxyMethod>& out, std::unordered_set<std::string>& seen) {
    SymbolTable& sym = u.Symbols();
    for (JMethod& m : c->methods) {
        std::string_view name = sym.Str(m.name);
        if (m.IsStatic() || m.IsPrivate() || name == "<clinit>")
            continue;
        if (seen.insert(std::string(name) + std::string(sym.Str(m.desc))).second)
            out.push_back({name, sym.Str(m.desc), sym.Str(c->name)});
    }
    for (JClass* i : c->interfaces)
        CollectMethods(u, i, out, seen);
}

std::string Dotted(std::string_view internal) {
    std::string s(internal);
    for (char& c : s)
        if (c == '/')
            c = '.';
    return s;
}

// Pushes the Class of a type: primitives through their wrapper's TYPE, the rest by name.
void PushType(CodeWriter& c, const TypeDesc& t) {
    static constexpr std::pair<BasicType, std::string_view> Wrappers[] = {
        {BasicType::Boolean, "java/lang/Boolean"}, {BasicType::Byte, "java/lang/Byte"},
        {BasicType::Char, "java/lang/Character"},  {BasicType::Short, "java/lang/Short"},
        {BasicType::Int, "java/lang/Integer"},      {BasicType::Long, "java/lang/Long"},
        {BasicType::Float, "java/lang/Float"},      {BasicType::Double, "java/lang/Double"}};
    if (!IsReference(t.type)) {
        for (auto [type, wrapper] : Wrappers)
            if (type == t.type)
                c.Field(Bc::GetStatic, wrapper, "TYPE", "Ljava/lang/Class;");
        return;
    }
    std::string_view text = t.text;
    std::string name = text.front() == '[' ? Dotted(text) : Dotted(text.substr(1, text.size() - 2));
    c.PushString(name);
    c.Invoke(Bc::InvokeStatic, "java/lang/Class", "forName", "(Ljava/lang/String;)Ljava/lang/Class;");
}

} // namespace

std::string ProxyName(Universe& u, std::span<JClass* const> interfaces) {
    SymbolTable& sym = u.Symbols();
    std::string package = "jdk/internal/rift/proxy";
    u64 hash = 0xcbf29ce484222325ull;
    for (JClass* i : interfaces) {
        std::string_view n = sym.Str(i->name);
        for (char ch : n)
            hash = (hash ^ u8(ch)) * 0x100000001b3ull;
        hash = (hash ^ ';') * 0x100000001b3ull;
        // A proxy for a package-private interface lives in that interface's package.
        if (!(i->access & AccPublic)) {
            usize slash = n.rfind('/');
            package = slash == std::string_view::npos ? std::string() : std::string(n.substr(0, slash));
        }
    }
    return std::format("{}{}{}{:016x}", package, package.empty() ? "" : "/", ProxyPrefix, hash);
}

std::vector<u8> ProxyBytes(Universe& u, std::span<JClass* const> interfaces) {
    std::vector<std::string> names;
    for (JClass* i : interfaces)
        names.emplace_back(u.Symbols().Str(i->name));
    std::string name = ProxyName(u, interfaces);
    ClassWriter w(name, "java/lang/reflect/Proxy", AccPublic | AccFinal | AccSuper | AccSynthetic);
    for (const std::string& n : names)
        w.AddInterface(n);

    std::vector<ProxyMethod> methods{{"hashCode", "()I", "java/lang/Object"},
                                     {"equals", "(Ljava/lang/Object;)Z", "java/lang/Object"},
                                     {"toString", "()Ljava/lang/String;", "java/lang/Object"}};
    std::unordered_set<std::string> seen;
    for (const ProxyMethod& m : methods)
        seen.insert(std::string(m.name) + std::string(m.desc));
    for (JClass* i : interfaces)
        CollectMethods(u, i, methods, seen);

    for (usize i = 0; i < methods.size(); ++i)
        w.AddField(AccPrivate | AccStatic, std::format("m{}", i), "Ljava/lang/reflect/Method;");

    {
        CodeWriter& c = w.BeginMethod(AccPublic, "<init>", "(Ljava/lang/reflect/InvocationHandler;)V");
        c.Load(BasicType::Object, 0);
        c.Load(BasicType::Object, 1);
        c.Invoke(Bc::InvokeSpecial, "java/lang/reflect/Proxy", "<init>", "(Ljava/lang/reflect/InvocationHandler;)V");
        c.Return(BasicType::Void);
        w.EndMethod(2);
    }

    for (usize i = 0; i < methods.size(); ++i) {
        const ProxyMethod& m = methods[i];
        CodeWriter& c = w.BeginMethod(AccPublic | AccFinal, m.name, m.desc);
        c.Load(BasicType::Object, 0);
        c.Field(Bc::GetField, "java/lang/reflect/Proxy", "h", "Ljava/lang/reflect/InvocationHandler;");
        c.Load(BasicType::Object, 0);
        c.Field(Bc::GetStatic, name, std::format("m{}", i), "Ljava/lang/reflect/Method;");
        std::vector<TypeDesc> params;
        MethodDescIterator it(m.desc);
        for (TypeDesc t; it.Next(t);)
            params.push_back(t);
        u16 slot = 1;
        if (params.empty()) {
            c.PushNull();
        } else {
            c.PushInt(i32(params.size()));
            c.TypeOp(Bc::ANewArray, "java/lang/Object");
            for (usize k = 0; k < params.size(); ++k) {
                c.Dup();
                c.PushInt(i32(k));
                c.Load(params[k].type, slot);
                slot += u16(SlotCount(params[k].type));
                c.Convert(params[k], {BasicType::Object, "Ljava/lang/Object;", 0});
                c.Op(Bc::AAStore, -3);
            }
        }
        c.Invoke(Bc::InvokeInterface, "java/lang/reflect/InvocationHandler", "invoke",
                 "(Ljava/lang/Object;Ljava/lang/reflect/Method;[Ljava/lang/Object;)Ljava/lang/Object;", true);
        TypeDesc ret = it.Return();
        if (ret.type == BasicType::Void) {
            c.Pop(BasicType::Object);
        } else {
            c.Convert({BasicType::Object, "Ljava/lang/Object;", 0}, ret);
        }
        c.Return(ret.type);
        w.EndMethod(slot);
    }

    {
        CodeWriter& c = w.BeginMethod(AccStatic, "<clinit>", "()V");
        for (usize i = 0; i < methods.size(); ++i) {
            const ProxyMethod& m = methods[i];
            c.PushString(Dotted(m.owner));
            c.Invoke(Bc::InvokeStatic, "java/lang/Class", "forName", "(Ljava/lang/String;)Ljava/lang/Class;");
            c.PushString(m.name);
            std::vector<TypeDesc> params;
            MethodDescIterator it(m.desc);
            for (TypeDesc t; it.Next(t);)
                params.push_back(t);
            c.PushInt(i32(params.size()));
            c.TypeOp(Bc::ANewArray, "java/lang/Class");
            for (usize k = 0; k < params.size(); ++k) {
                c.Dup();
                c.PushInt(i32(k));
                PushType(c, params[k]);
                c.Op(Bc::AAStore, -3);
            }
            c.Invoke(Bc::InvokeVirtual, "java/lang/Class", "getMethod",
                     "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
            c.Field(Bc::PutStatic, name, std::format("m{}", i), "Ljava/lang/reflect/Method;");
        }
        c.Return(BasicType::Void);
        w.EndMethod(0);
    }

    return w.Finish();
}

JClass* ProxyClass(Universe& u, std::span<JClass* const> interfaces, std::string& error, std::vector<u8>* bytes) {
    if (JClass* c = u.Loaded(ProxyName(u, interfaces)))
        return c;
    std::vector<u8> file = ProxyBytes(u, interfaces);
    if (bytes)
        *bytes = file;
    return u.DefineClass(std::move(file), error);
}

bool ProxyInterfaces(std::span<const u8> b, std::vector<std::string>& interfaces) {
    usize at = 8;
    bool ok = true;
    auto u1 = [&] { return at < b.size() ? b[at++] : (ok = false, u8(0)); };
    auto u2 = [&] { u16 v = u16(u1() << 8); return u16(v | u1()); };
    u16 count = u2();
    std::vector<std::string_view> utf8(count);
    std::vector<u16> classes(count);
    for (u16 i = 1; i < count && ok; ++i) {
        switch (u1()) {
        case 1: {
            u16 len = u2();
            if (at + len > b.size())
                return false;
            utf8[i] = {reinterpret_cast<const char*>(b.data() + at), len};
            at += len;
            break;
        }
        case 7:
            classes[i] = u2();
            break;
        case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18:
            at += 4;
            break;
        case 5: case 6:
            at += 8;
            ++i;
            break;
        case 8: case 16: case 19: case 20:
            at += 2;
            break;
        case 15:
            at += 3;
            break;
        default:
            return false;
        }
    }
    auto className = [&](u16 i) { return i < count && classes[i] < count ? utf8[classes[i]] : std::string_view(); };
    at += 4; // access, this
    if (className(u2()) != "java/lang/reflect/Proxy")
        return false;
    for (u16 n = u2(); n > 0 && ok; --n)
        interfaces.emplace_back(className(u2()));
    return ok;
}

void AnnotationTypes(const JClass& owner, std::span<const u8> b, std::vector<Symbol>& types, bool parameters) {
    if (!owner.file || b.size() < (parameters ? 1u : 2u))
        return;
    const ConstantPool& pool = owner.file->pool;
    usize at = 0;
    bool ok = true;
    auto u2 = [&] {
        if (at + 2 > b.size()) {
            ok = false;
            return u16(0);
        }
        u16 v = u16(b[at] << 8 | b[at + 1]);
        at += 2;
        return v;
    };
    std::function<void()> annotation, value;
    annotation = [&] {
        types.push_back(pool.Utf8(u2()));
        for (u16 n = u2(); n > 0 && ok; --n) {
            u2();
            value();
        }
    };
    value = [&] {
        if (at >= b.size()) {
            ok = false;
            return;
        }
        u8 tag = b[at++];
        switch (tag) {
        case 'e':
            u2(), u2();
            break;
        case '@':
            annotation();
            break;
        case '[':
            for (u16 n = u2(); n > 0 && ok; --n)
                value();
            break;
        default:
            u2();
            break;
        }
    };
    if (parameters) {
        for (u8 p = b[at++]; p > 0 && ok; --p)
            for (u16 n = u2(); n > 0 && ok; --n)
                annotation();
        return;
    }
    for (u16 n = u2(); n > 0 && ok; --n)
        annotation();
}

} // namespace Rift
