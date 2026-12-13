#include "Rift/ClassFile/FrozenClasses.h"

#include "Rift/ClassFile/ClassFileParser.h"

#include <algorithm>
#include <cstring>

namespace Rift {

namespace {

constexpr u32 Magic = 0x534C4352; // "RCLS"
constexpr u32 Version = 3;

struct Header {
    u32 magic;
    u32 version;
    u32 symbols;
    u32 symbolsSize;
    u32 index;
    u32 count;
};

// Records are a stream of scalars and arrays; an array is its length, then its elements aligned for their type,
// so the reader can view them in place.
struct Writer {
    std::vector<u8>& out;

    void Align(usize a) { out.resize((out.size() + a - 1) / a * a); }
    template <typename T> void Put(T v) {
        Align(alignof(T));
        usize at = out.size();
        out.resize(at + sizeof(T));
        std::memcpy(out.data() + at, &v, sizeof(T));
    }
    void Sym(Symbol s) { Put<u32>(s.id); }
    template <typename T> void Array(std::span<const T> a) {
        static_assert(std::is_trivially_copyable_v<T>);
        Put<u32>(u32(a.size()));
        if (a.empty())
            return;
        Align(alignof(T) < 8 ? 8 : alignof(T));
        usize at = out.size();
        out.resize(at + a.size_bytes());
        std::memcpy(out.data() + at, a.data(), a.size_bytes());
    }
};

struct Reader {
    const u8* base;
    usize pos;

    void Align(usize a) { pos = (pos + a - 1) / a * a; }
    template <typename T> T Get() {
        Align(alignof(T));
        T v;
        std::memcpy(&v, base + pos, sizeof(T));
        pos += sizeof(T);
        return v;
    }
    Symbol Sym() { return {Get<u32>()}; }
    template <typename T> std::span<const T> Array() {
        u32 n = Get<u32>();
        if (!n)
            return {};
        Align(alignof(T) < 8 ? 8 : alignof(T));
        auto* p = reinterpret_cast<const T*>(base + pos);
        pos += usize(n) * sizeof(T);
        return {p, n};
    }
};

void WriteClass(Writer& w, const ClassFile& cf) {
    w.Put<u16>(cf.minor);
    w.Put<u16>(cf.major);
    w.Put<u16>(cf.access);
    w.Put<u8>(cf.isRecord);
    for (Symbol s : {cf.name, cf.super, cf.signature, cf.sourceFile, cf.nestHost, cf.enclosingClass,
                     cf.enclosingMethodName, cf.enclosingMethodDesc})
        w.Sym(s);
    w.Array(cf.interfaces);
    w.Array<CpTag>(cf.pool.m_tags);
    w.Array<u32>(cf.pool.m_values);
    w.Array(cf.annotations);
    w.Array(cf.invisibleAnnotations);
    w.Array(cf.typeAnnotations);
    w.Array(cf.innerClasses);
    w.Array(cf.nestMembers);
    w.Array(cf.permittedSubclasses);
    w.Put<u32>(u32(cf.bootstrapMethods.size()));
    for (const BootstrapMethod& b : cf.bootstrapMethods) {
        w.Put<u16>(b.handle);
        w.Array(b.arguments);
    }
    w.Put<u32>(u32(cf.recordComponents.size()));
    for (const RecordComponent& r : cf.recordComponents) {
        w.Sym(r.name);
        w.Sym(r.desc);
        w.Sym(r.signature);
        w.Array(r.annotations);
    }
    w.Put<u32>(u32(cf.fields.size()));
    for (const FieldInfo& f : cf.fields) {
        w.Put<u16>(f.access);
        w.Put<u16>(f.constantValue);
        w.Sym(f.name);
        w.Sym(f.desc);
        w.Sym(f.signature);
        w.Array(f.annotations);
        w.Array(f.typeAnnotations);
    }
    w.Put<u32>(u32(cf.methods.size()));
    for (const MethodInfo& m : cf.methods) {
        w.Put<u16>(m.access);
        w.Put<u8>(u8((m.code ? 1 : 0) | (m.extras ? 2 : 0)));
        w.Sym(m.name);
        w.Sym(m.desc);
        w.Sym(m.signature);
        if (m.code) {
            w.Put<u16>(m.code->maxStack);
            w.Put<u16>(m.code->maxLocals);
            w.Array(m.code->bytecode);
            w.Array(m.code->handlers);
            w.Array(m.code->lines);
            w.Array(m.code->locals);
        }
        if (m.extras) {
            w.Array(m.extras->exceptions);
            w.Array(m.extras->parameters);
            w.Array(m.extras->annotations);
            w.Array(m.extras->parameterAnnotations);
            w.Array(m.extras->annotationDefault);
            w.Array(m.extras->typeAnnotations);
        }
    }
}

template <typename T> std::span<T> NewArray(Arena& arena, u32 n) { return {n ? arena.NewArray<T>(n) : nullptr, n}; }

const ClassFile* ReadClass(Reader& r, Arena& arena) {
    auto* cf = arena.New<ClassFile>();
    cf->minor = r.Get<u16>();
    cf->major = r.Get<u16>();
    cf->access = r.Get<u16>();
    cf->isRecord = r.Get<u8>() != 0;
    cf->name = r.Sym();
    cf->super = r.Sym();
    cf->signature = r.Sym();
    cf->sourceFile = r.Sym();
    cf->nestHost = r.Sym();
    cf->enclosingClass = r.Sym();
    cf->enclosingMethodName = r.Sym();
    cf->enclosingMethodDesc = r.Sym();
    cf->interfaces = r.Array<Symbol>();
    // The pool is only read once parsed; the views are mutable for the parser's sake.
    auto tags = r.Array<CpTag>();
    auto values = r.Array<u32>();
    cf->pool.m_tags = {const_cast<CpTag*>(tags.data()), tags.size()};
    cf->pool.m_values = {const_cast<u32*>(values.data()), values.size()};
    cf->annotations = r.Array<u8>();
    cf->invisibleAnnotations = r.Array<u8>();
    cf->typeAnnotations = r.Array<u8>();
    cf->innerClasses = r.Array<InnerClass>();
    cf->nestMembers = r.Array<Symbol>();
    cf->permittedSubclasses = r.Array<Symbol>();
    auto bootstraps = NewArray<BootstrapMethod>(arena, r.Get<u32>());
    for (BootstrapMethod& b : bootstraps) {
        b.handle = r.Get<u16>();
        b.arguments = r.Array<u16>();
    }
    cf->bootstrapMethods = bootstraps;
    auto records = NewArray<RecordComponent>(arena, r.Get<u32>());
    for (RecordComponent& c : records) {
        c.name = r.Sym();
        c.desc = r.Sym();
        c.signature = r.Sym();
        c.annotations = r.Array<u8>();
    }
    cf->recordComponents = records;
    auto fields = NewArray<FieldInfo>(arena, r.Get<u32>());
    for (FieldInfo& f : fields) {
        f.access = r.Get<u16>();
        f.constantValue = r.Get<u16>();
        f.name = r.Sym();
        f.desc = r.Sym();
        f.signature = r.Sym();
        f.annotations = r.Array<u8>();
        f.typeAnnotations = r.Array<u8>();
    }
    cf->fields = fields;
    auto methods = NewArray<MethodInfo>(arena, r.Get<u32>());
    for (MethodInfo& m : methods) {
        m.access = r.Get<u16>();
        u8 has = r.Get<u8>();
        m.name = r.Sym();
        m.desc = r.Sym();
        m.signature = r.Sym();
        m.code = nullptr;
        m.extras = nullptr;
        if (has & 1) {
            auto* code = arena.New<Code>();
            code->maxStack = r.Get<u16>();
            code->maxLocals = r.Get<u16>();
            code->bytecode = r.Array<u8>();
            code->handlers = r.Array<ExceptionHandler>();
            code->lines = r.Array<LineNumber>();
            code->locals = r.Array<LocalVariable>();
            m.code = code;
        }
        if (has & 2) {
            auto* extras = arena.New<MethodExtras>();
            extras->exceptions = r.Array<Symbol>();
            extras->parameters = r.Array<MethodParameter>();
            extras->annotations = r.Array<u8>();
            extras->parameterAnnotations = r.Array<u8>();
            extras->annotationDefault = r.Array<u8>();
            extras->typeAnnotations = r.Array<u8>();
            m.extras = extras;
        }
    }
    cf->methods = methods;
    return cf;
}

} // namespace

ClassFreezer::ClassFreezer() = default;

bool ClassFreezer::Add(std::vector<u8> bytes, bool library) {
    ClassFileParser parser(m_arena, m_symbols);
    ClassFileError err;
    std::vector<u8>& kept = m_bytes.emplace_back(std::move(bytes));
    const ClassFile* cf = parser.Parse(kept, err);
    if (!cf)
        return false;
    if (m_names.insert(cf->name.id).second)
        m_classes.push_back({cf, library});
    return true;
}

std::vector<u8> ClassFreezer::Finish() {
    std::vector<u8> records;
    Writer w{records};
    struct Placed {
        u32 name, record, library;
    };
    std::vector<Placed> index;
    for (const Entry& e : m_classes) {
        w.Align(8);
        index.push_back({e.file->name.id, u32(records.size()), e.library});
        WriteClass(w, *e.file);
    }
    std::sort(index.begin(), index.end(), [](const Placed& a, const Placed& b) { return a.name < b.name; });
    std::vector<u8> symbols = m_symbols.Freeze();
    auto align8 = [](usize v) { return (v + 7) / 8 * 8; };
    usize symbolsAt = align8(sizeof(Header));
    usize indexAt = align8(symbolsAt + symbols.size());
    usize recordsAt = align8(indexAt + index.size() * sizeof(Placed));
    std::vector<u8> out(recordsAt + records.size());
    for (Placed& p : index)
        p.record += u32(recordsAt);
    Header h{Magic, Version, u32(symbolsAt), u32(symbols.size()), u32(indexAt), u32(index.size())};
    std::memcpy(out.data(), &h, sizeof h);
    std::memcpy(out.data() + symbolsAt, symbols.data(), symbols.size());
    std::memcpy(out.data() + indexAt, index.data(), index.size() * sizeof(Placed));
    std::memcpy(out.data() + recordsAt, records.data(), records.size());
    return out;
}

bool FrozenClasses::Open(std::span<const u8> bytes, SymbolTable& symbols) {
    if (bytes.size() < sizeof(Header) || reinterpret_cast<uintptr_t>(bytes.data()) % 8)
        return false;
    Header h;
    std::memcpy(&h, bytes.data(), sizeof h);
    if (h.magic != Magic || h.version != Version || usize(h.symbols) + h.symbolsSize > bytes.size() ||
        usize(h.index) + usize(h.count) * sizeof(IndexEntry) > bytes.size())
        return false;
    if (!symbols.Adopt(bytes.subspan(h.symbols, h.symbolsSize)))
        return false;
    m_bytes = bytes;
    m_index = reinterpret_cast<const IndexEntry*>(bytes.data() + h.index);
    m_count = h.count;
    return true;
}

const ClassFile* FrozenClasses::Load(Symbol name, Arena& arena, bool& library) const {
    const IndexEntry* end = m_index + m_count;
    const IndexEntry* e =
        std::lower_bound(m_index, end, name.id, [](const IndexEntry& a, u32 id) { return a.name < id; });
    if (e == end || e->name != name.id)
        return nullptr;
    library = e->library != 0;
    Reader r{m_bytes.data(), e->record};
    return ReadClass(r, arena);
}

} // namespace Rift
