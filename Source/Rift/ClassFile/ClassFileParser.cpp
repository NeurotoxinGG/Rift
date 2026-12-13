#include "Rift/ClassFile/ClassFileParser.h"

#include "Rift/Support/Arena.h"
#include "Rift/Support/ByteReader.h"

#include <cstdio>

namespace Rift {

const MethodInfo* ClassFile::FindMethod(Symbol n, Symbol d) const {
    for (const MethodInfo& m : methods)
        if (m.name == n && m.desc == d)
            return &m;
    return nullptr;
}

const FieldInfo* ClassFile::FindField(Symbol n, Symbol d) const {
    for (const FieldInfo& f : fields)
        if (f.name == n && f.desc == d)
            return &f;
    return nullptr;
}

namespace {

constexpr u16 MaxSupportedMajor = 71;

enum class Attr : u8 {
    Unknown,
    Code,
    ConstantValue,
    Exceptions,
    Signature,
    SourceFile,
    LineNumberTable,
    LocalVariableTable,
    StackMapTable,
    BootstrapMethods,
    InnerClasses,
    EnclosingMethod,
    NestHost,
    NestMembers,
    PermittedSubclasses,
    Record,
    MethodParameters,
    AnnotationDefault,
    RuntimeVisibleAnnotations,
    RuntimeInvisibleAnnotations,
    RuntimeVisibleParameterAnnotations,
    RuntimeVisibleTypeAnnotations,
};

class Parser {
public:
    Parser(Arena& arena, SymbolTable& symbols, std::span<const u8> bytes, ClassFileError& error)
        : m_arena(arena), m_symbols(symbols), m_r(bytes), m_error(error) {}

    const ClassFile* Run();

private:
    template <typename T> std::span<T> Array(usize n) { return {n ? m_arena.NewArray<T>(n) : nullptr, n}; }

    bool Fail(const char* msg) {
        if (m_error.message.empty())
            m_error.message = msg;
        return false;
    }

    bool ParsePool();
    Attr Classify(u16 nameIndex) const;
    Symbol ClassAt(u16 i) { return i ? m_cf->pool.ClassName(i) : Symbol{}; }
    Symbol Utf8At(u16 i) { return i ? m_cf->pool.Utf8(i) : Symbol{}; }
    std::span<const Symbol> ClassList(ByteReader& r);
    bool ParseField(FieldInfo& f);
    bool ParseMethod(MethodInfo& m);
    bool ParseCode(ByteReader r, Code& code);
    bool ParseClassAttributes();
    bool ParseRecord(ByteReader r);

    Arena& m_arena;
    SymbolTable& m_symbols;
    ByteReader m_r;
    ClassFileError& m_error;
    ClassFile* m_cf = nullptr;
    Symbol m_attrNames[22];
};

bool Parser::ParsePool() {
    u16 count = m_r.U2();
    if (!count)
        return Fail("empty constant pool");
    auto tags = Array<CpTag>(count);
    auto values = Array<u32>(count);
    for (u16 i = 1; i < count; ++i) {
        CpTag tag = CpTag(m_r.U1());
        tags[i] = tag;
        switch (tag) {
        case CpTag::Utf8: {
            u16 len = m_r.U2();
            auto b = m_r.Bytes(len);
            values[i] = m_symbols.Intern({reinterpret_cast<const char*>(b.data()), b.size()}).id;
            break;
        }
        case CpTag::Integer:
        case CpTag::Float:
            values[i] = m_r.U4();
            break;
        case CpTag::Long:
        case CpTag::Double: {
            values[i] = m_r.U4();
            if (++i >= count)
                return Fail("wide constant at end of pool");
            values[i] = m_r.U4();
            break;
        }
        case CpTag::Class:
        case CpTag::String:
        case CpTag::MethodType:
        case CpTag::Module:
        case CpTag::Package:
            values[i] = m_r.U2();
            break;
        case CpTag::Fieldref:
        case CpTag::Methodref:
        case CpTag::InterfaceMethodref:
        case CpTag::NameAndType:
        case CpTag::Dynamic:
        case CpTag::InvokeDynamic: {
            u32 lo = m_r.U2();
            values[i] = lo | u32(m_r.U2()) << 16;
            break;
        }
        case CpTag::MethodHandle: {
            u32 kind = m_r.U1();
            values[i] = kind | u32(m_r.U2()) << 16;
            break;
        }
        default:
            return Fail("bad constant pool tag");
        }
        if (!m_r.Ok())
            return Fail("truncated constant pool");
    }
    m_cf->pool.m_tags = tags;
    m_cf->pool.m_values = values;
    return true;
}

Attr Parser::Classify(u16 nameIndex) const {
    Symbol s = m_cf->pool.Utf8(nameIndex);
    for (u32 i = 1; i < std::size(m_attrNames); ++i)
        if (m_attrNames[i] == s)
            return Attr(i);
    return Attr::Unknown;
}

std::span<const Symbol> Parser::ClassList(ByteReader& r) {
    u16 n = r.U2();
    auto out = Array<Symbol>(n);
    for (u16 i = 0; i < n; ++i)
        out[i] = ClassAt(r.U2());
    return out;
}

bool Parser::ParseField(FieldInfo& f) {
    f.access = m_r.U2();
    f.name = Utf8At(m_r.U2());
    f.desc = Utf8At(m_r.U2());
    u16 attrs = m_r.U2();
    for (u16 a = 0; a < attrs; ++a) {
        Attr kind = Classify(m_r.U2());
        u32 len = m_r.U4();
        ByteReader r(m_r.Bytes(len));
        switch (kind) {
        case Attr::ConstantValue:
            f.constantValue = r.U2();
            break;
        case Attr::Signature:
            f.signature = Utf8At(r.U2());
            break;
        case Attr::RuntimeVisibleAnnotations:
            f.annotations = {r.Cursor(), len};
            break;
        case Attr::RuntimeVisibleTypeAnnotations:
            f.typeAnnotations = {r.Cursor(), len};
            break;
        default:
            break;
        }
    }
    return m_r.Ok() && f.name && f.desc ? true : Fail("bad field");
}

bool Parser::ParseCode(ByteReader r, Code& code) {
    code.maxStack = r.U2();
    code.maxLocals = r.U2();
    u32 len = r.U4();
    if (!len || len > 65535)
        return Fail("bad code length");
    code.bytecode = r.Bytes(len);
    u16 nh = r.U2();
    auto handlers = Array<ExceptionHandler>(nh);
    for (u16 i = 0; i < nh; ++i) {
        handlers[i].startPc = r.U2();
        handlers[i].endPc = r.U2();
        handlers[i].handlerPc = r.U2();
        handlers[i].catchType = ClassAt(r.U2());
    }
    code.handlers = handlers;
    u16 attrs = r.U2();
    for (u16 a = 0; a < attrs; ++a) {
        Attr kind = Classify(r.U2());
        u32 alen = r.U4();
        ByteReader sub(r.Bytes(alen));
        switch (kind) {
        case Attr::LineNumberTable: {
            u16 n = sub.U2();
            auto lines = Array<LineNumber>(n);
            for (u16 i = 0; i < n; ++i) {
                lines[i].pc = sub.U2();
                lines[i].line = sub.U2();
            }
            code.lines = lines;
            break;
        }
        case Attr::LocalVariableTable: {
            u16 n = sub.U2();
            auto locals = Array<LocalVariable>(n);
            for (u16 i = 0; i < n; ++i) {
                locals[i].startPc = sub.U2();
                locals[i].length = sub.U2();
                locals[i].name = Utf8At(sub.U2());
                sub.U2();
                locals[i].slot = sub.U2();
                locals[i].reserved = 0;
            }
            code.locals = locals;
            break;
        }
        default:
            break;
        }
    }
    return r.Ok() ? true : Fail("truncated Code attribute");
}

bool Parser::ParseMethod(MethodInfo& m) {
    m.access = m_r.U2();
    m.name = Utf8At(m_r.U2());
    m.desc = Utf8At(m_r.U2());
    MethodExtras extras;
    u16 attrs = m_r.U2();
    for (u16 a = 0; a < attrs; ++a) {
        Attr kind = Classify(m_r.U2());
        u32 len = m_r.U4();
        Blob blob = m_r.Bytes(len);
        ByteReader r(blob);
        switch (kind) {
        case Attr::Code: {
            auto* code = m_arena.New<Code>();
            if (!ParseCode(r, *code))
                return false;
            m.code = code;
            break;
        }
        case Attr::Exceptions:
            extras.exceptions = ClassList(r);
            break;
        case Attr::Signature:
            m.signature = Utf8At(r.U2());
            break;
        case Attr::MethodParameters: {
            u8 n = r.U1();
            auto params = Array<MethodParameter>(n);
            for (u8 i = 0; i < n; ++i) {
                params[i].name = Utf8At(r.U2());
                params[i].access = r.U2();
            }
            extras.parameters = params;
            break;
        }
        case Attr::RuntimeVisibleAnnotations:
            extras.annotations = blob;
            break;
        case Attr::RuntimeVisibleParameterAnnotations:
            extras.parameterAnnotations = blob;
            break;
        case Attr::AnnotationDefault:
            extras.annotationDefault = blob;
            break;
        case Attr::RuntimeVisibleTypeAnnotations:
            extras.typeAnnotations = blob;
            break;
        default:
            break;
        }
    }
    if (!extras.exceptions.empty() || !extras.parameters.empty() || !extras.annotations.empty() ||
        !extras.parameterAnnotations.empty() || !extras.annotationDefault.empty() || !extras.typeAnnotations.empty())
        m.extras = m_arena.New<MethodExtras>(extras);
    return m_r.Ok() && m.name && m.desc ? true : Fail("bad method");
}

bool Parser::ParseRecord(ByteReader r) {
    u16 n = r.U2();
    auto comps = Array<RecordComponent>(n);
    for (u16 i = 0; i < n; ++i) {
        comps[i].name = Utf8At(r.U2());
        comps[i].desc = Utf8At(r.U2());
        u16 attrs = r.U2();
        for (u16 a = 0; a < attrs; ++a) {
            Attr kind = Classify(r.U2());
            u32 len = r.U4();
            Blob blob = r.Bytes(len);
            if (kind == Attr::Signature)
                comps[i].signature = Utf8At(ByteReader(blob).U2());
            else if (kind == Attr::RuntimeVisibleAnnotations)
                comps[i].annotations = blob;
        }
    }
    m_cf->recordComponents = comps;
    m_cf->isRecord = true;
    return r.Ok();
}

bool Parser::ParseClassAttributes() {
    u16 attrs = m_r.U2();
    for (u16 a = 0; a < attrs; ++a) {
        Attr kind = Classify(m_r.U2());
        u32 len = m_r.U4();
        Blob blob = m_r.Bytes(len);
        ByteReader r(blob);
        switch (kind) {
        case Attr::SourceFile:
            m_cf->sourceFile = Utf8At(r.U2());
            break;
        case Attr::Signature:
            m_cf->signature = Utf8At(r.U2());
            break;
        case Attr::BootstrapMethods: {
            u16 n = r.U2();
            auto bsms = Array<BootstrapMethod>(n);
            for (u16 i = 0; i < n; ++i) {
                bsms[i].handle = r.U2();
                u16 argc = r.U2();
                auto args = Array<u16>(argc);
                for (u16 j = 0; j < argc; ++j)
                    args[j] = r.U2();
                bsms[i].arguments = args;
            }
            m_cf->bootstrapMethods = bsms;
            break;
        }
        case Attr::InnerClasses: {
            u16 n = r.U2();
            auto inner = Array<InnerClass>(n);
            for (u16 i = 0; i < n; ++i) {
                inner[i].inner = ClassAt(r.U2());
                inner[i].outer = ClassAt(r.U2());
                inner[i].name = Utf8At(r.U2());
                inner[i].access = r.U2();
            }
            m_cf->innerClasses = inner;
            break;
        }
        case Attr::EnclosingMethod: {
            m_cf->enclosingClass = ClassAt(r.U2());
            u16 nat = r.U2();
            if (nat)
                m_cf->pool.NameAndType(nat, m_cf->enclosingMethodName, m_cf->enclosingMethodDesc);
            break;
        }
        case Attr::NestHost:
            m_cf->nestHost = ClassAt(r.U2());
            break;
        case Attr::NestMembers:
            m_cf->nestMembers = ClassList(r);
            break;
        case Attr::PermittedSubclasses:
            m_cf->permittedSubclasses = ClassList(r);
            break;
        case Attr::Record:
            if (!ParseRecord(r))
                return Fail("bad Record attribute");
            break;
        case Attr::RuntimeVisibleAnnotations:
            m_cf->annotations = blob;
            break;
        case Attr::RuntimeInvisibleAnnotations:
            m_cf->invisibleAnnotations = blob;
            break;
        case Attr::RuntimeVisibleTypeAnnotations:
            m_cf->typeAnnotations = blob;
            break;
        default:
            break;
        }
    }
    return m_r.Ok();
}

const ClassFile* Parser::Run() {
    static constexpr const char* names[] = {"",
                                            "Code",
                                            "ConstantValue",
                                            "Exceptions",
                                            "Signature",
                                            "SourceFile",
                                            "LineNumberTable",
                                            "LocalVariableTable",
                                            "StackMapTable",
                                            "BootstrapMethods",
                                            "InnerClasses",
                                            "EnclosingMethod",
                                            "NestHost",
                                            "NestMembers",
                                            "PermittedSubclasses",
                                            "Record",
                                            "MethodParameters",
                                            "AnnotationDefault",
                                            "RuntimeVisibleAnnotations",
                                            "RuntimeInvisibleAnnotations",
                                            "RuntimeVisibleParameterAnnotations",
                                            "RuntimeVisibleTypeAnnotations"};
    static_assert(std::size(names) == std::size(decltype(m_attrNames){}));
    for (u32 i = 1; i < std::size(names); ++i)
        m_attrNames[i] = m_symbols.Intern(names[i]);

    if (m_r.U4() != 0xcafebabe) {
        Fail("bad magic");
        return nullptr;
    }
    m_cf = m_arena.New<ClassFile>();
    m_cf->minor = m_r.U2();
    m_cf->major = m_r.U2();
    if (m_cf->major < 45 || m_cf->major > MaxSupportedMajor) {
        Fail("unsupported class file version");
        return nullptr;
    }
    if (!ParsePool())
        return nullptr;
    m_cf->access = m_r.U2();
    m_cf->name = ClassAt(m_r.U2());
    m_cf->super = ClassAt(m_r.U2());
    m_cf->interfaces = ClassList(m_r);
    if (!m_cf->name) {
        Fail("bad this_class");
        return nullptr;
    }
    auto fields = Array<FieldInfo>(m_r.U2());
    for (FieldInfo& f : fields)
        if (!ParseField(f))
            return nullptr;
    m_cf->fields = fields;
    auto methods = Array<MethodInfo>(m_r.U2());
    for (MethodInfo& m : methods)
        if (!ParseMethod(m))
            return nullptr;
    m_cf->methods = methods;
    if (!ParseClassAttributes()) {
        Fail("truncated class attributes");
        return nullptr;
    }
    return m_cf;
}

} // namespace

const ClassFile* ClassFileParser::Parse(std::span<const u8> bytes, ClassFileError& error) {
    Parser p(m_arena, m_symbols, bytes, error);
    return p.Run();
}

} // namespace Rift
