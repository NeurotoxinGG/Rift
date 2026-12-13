#include "Rift/Runtime/Vm.h"
#include "Rift/Runtime/Jit.h"

#include "Rift/Runtime/MemoryReport.h"
#include "Rift/Runtime/VirtualMemory.h"

#include "Rift/ClassFile/ClassPath.h"
#include "Rift/Runtime/Heap.h"
#include "Rift/Runtime/HeapArchive.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Lib/Natives/Natives.h"
#include "Rift/Support/BootTrace.h"
#include "Rift/Support/Sampler.h"

#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#include <dbghelp.h>
#endif

namespace Rift::Runtime {

std::string_view RClass::Name() const { return CurrentThread ? CurrentThread->vm->Sym().Str(jc->name) : "?"; }

u32 FrameBci(const Frame* f) {
    u32 site = FrameSite(f);
    const FrameInfo* c = f->code;
    return site < c->siteCount ? c->siteBcis[site] : 0;
}

u32 FrameSite(const Frame* f) {
    const FrameInfo* c = f->code;
    u32 site = f->pc;
    if (c->callCount) {
        // The frame record lies in its method's fixed stack frame, and the return address of the call the frame is
        // suspended in is the first word below it that points into the method's code.
        auto* p = reinterpret_cast<const u64*>(f);
        u64 lo = u64(c->code), hi = lo + c->codeSize;
        for (u32 i = 1; i <= 8192; ++i) {
            u64 v = p[-i32(i)];
            if (v <= lo || v > hi)
                continue;
            const u32* end = c->callReturns + c->callCount;
            const u32* at = std::lower_bound(c->callReturns, end, u32(v - lo));
            if (at != end && *at == u32(v - lo) && c->callSites[at - c->callReturns] != FrameInfo::ExplicitSite)
                site = c->callSites[at - c->callReturns];
            break;
        }
    }
    return site;
}

const FrameInfo* NativeFrameInfo(JMethod* m) {
    std::atomic_ref<const void*> slot(m->nativeFrame);
    if (const void* p = slot.load(std::memory_order_acquire))
        return static_cast<const FrameInfo*>(p);
    auto* info = new FrameInfo{};
    info->method = m;
    const void* expected = nullptr;
    if (!slot.compare_exchange_strong(expected, info, std::memory_order_acq_rel)) {
        delete info;
        return static_cast<const FrameInfo*>(expected);
    }
    return info;
}

std::vector<std::pair<JMethod*, u32>> VirtualFrames(const Frame* top) {
    std::vector<std::pair<JMethod*, u32>> frames;
    for (const Frame* f = top; f; f = f->parent)
        ForEachVirtualFrame(f, [&](JMethod* m, u32 bci) { frames.push_back({m, bci}); });
    return frames;
}

void ForEachVirtualFrame(const Frame* f, const std::function<void(JMethod*, u32)>& fn) {
    const FrameInfo* c = f->code;
    u32 bci = FrameBci(f);
    if (c->inlinedSiteCount) {
        u32 site = FrameSite(f);
        const u32* end = c->inlinedSites + c->inlinedSiteCount;
        const u32* at = std::lower_bound(c->inlinedSites, end, site);
        if (at != end && *at == site) {
            for (u32 id = c->inlinedFrameOf[at - c->inlinedSites]; id; id = c->inlined[id - 1].parent)
                fn(c->inlined[id - 1].method, c->inlined[id - 1].bci);
        }
    }
    fn(c->method, bci);
}

namespace {

u32 FieldSize(BasicType t) { return IsReference(t) ? 8 : BasicTypeSize(t); }

std::u16string DecodeUtf8(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    for (usize i = 0; i < s.size();) {
        u8 c = u8(s[i]);
        if (c < 0x80) {
            out.push_back(c);
            ++i;
        } else if ((c & 0xe0) == 0xc0 && i + 1 < s.size()) {
            out.push_back(char16_t(((c & 0x1f) << 6) | (u8(s[i + 1]) & 0x3f)));
            i += 2;
        } else if ((c & 0xf0) == 0xe0 && i + 2 < s.size()) {
            out.push_back(char16_t(((c & 0x0f) << 12) | ((u8(s[i + 1]) & 0x3f) << 6) | (u8(s[i + 2]) & 0x3f)));
            i += 3;
        } else if ((c & 0xf8) == 0xf0 && i + 3 < s.size()) {
            u32 cp = ((c & 0x07) << 18) | ((u8(s[i + 1]) & 0x3f) << 12) | ((u8(s[i + 2]) & 0x3f) << 6) |
                     (u8(s[i + 3]) & 0x3f);
            cp -= 0x10000;
            out.push_back(char16_t(0xd800 + (cp >> 10)));
            out.push_back(char16_t(0xdc00 + (cp & 0x3ff)));
            i += 4;
        } else {
            out.push_back(0xfffd);
            ++i;
        }
    }
    return out;
}

std::string EncodeUtf8(std::u16string_view s) {
    std::string out;
    out.reserve(s.size());
    for (usize i = 0; i < s.size(); ++i) {
        u32 c = s[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < s.size() && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000) {
            c = 0x10000 + ((c - 0xd800) << 10) + (s[i + 1] - 0xdc00);
            ++i;
        }
        if (c < 0x80) {
            out.push_back(char(c));
        } else if (c < 0x800) {
            out.push_back(char(0xc0 | (c >> 6)));
            out.push_back(char(0x80 | (c & 0x3f)));
        } else if (c < 0x10000) {
            out.push_back(char(0xe0 | (c >> 12)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3f)));
            out.push_back(char(0x80 | (c & 0x3f)));
        } else {
            out.push_back(char(0xf0 | (c >> 18)));
            out.push_back(char(0x80 | ((c >> 12) & 0x3f)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3f)));
            out.push_back(char(0x80 | (c & 0x3f)));
        }
    }
    return out;
}

} // namespace

std::u16string Utf8ToUtf16(std::string_view s) { return DecodeUtf8(s); }
std::string Utf16ToUtf8(std::u16string_view s) { return EncodeUtf8(s); }

Vm::Vm(Universe& u, ClassPath& cp, std::vector<std::string> classPath)
    : m_u(u), m_cp(cp), m_classPath(std::move(classPath)) {
    m_interp = std::make_unique<Interpreter>(*this);
    m_natives = std::make_unique<Natives>(*this);
    m_heap = std::make_unique<Heap>(*this);
    AddMemorySource("java heap committed", [this] { return m_heap->CommittedBytes(); });
    AddMemorySource("class files", [this] { return m_cp.ArenaBytes(); });
    AddMemorySource("  of which class file bytes", [this] { return m_cp.RawBytes(); });
    AddMemorySource("universe", [this] { return m_u.ArenaBytes(); });
    AddMemorySource("interpreter code", [this] { return m_interp ? m_interp->CodeBytes() : 0; });
    StartMemoryReport();
    m_trace = std::getenv("RIFT_TRACE") != nullptr;
    // A static final of an initialized class never changes again, except System.in, out and err, which their
    // setters rewrite natively.
    auto settled = [this](const JField* f) -> RClass* {
        if (compilingImage || !f->IsStatic() || !f->IsFinal() || f->IsVolatile())
            return nullptr;
        if (f->owner->id >= m_classes.size())
            return nullptr;
        RClass* c = m_classes[f->owner->id];
        if (!c || c->init != InitState::Initialized || Sym().Str(f->owner->name) == "java/lang/System")
            return nullptr;
        return c;
    };
    m_u.constantStatic = [this, settled](const JField* f) -> std::optional<u64> {
        if (!settled(f))
            return std::nullopt;
        const u8* p = StaticAddress(const_cast<JField*>(f));
        switch (f->type) {
        case BasicType::Boolean:
            return u64(*p & 1);
        case BasicType::Byte:
            return u64(i64(*reinterpret_cast<const i8*>(p)));
        case BasicType::Char:
            return u64(*reinterpret_cast<const u16*>(p));
        case BasicType::Short:
            return u64(i64(*reinterpret_cast<const i16*>(p)));
        case BasicType::Int:
            return u64(i64(*reinterpret_cast<const i32*>(p)));
        case BasicType::Float:
            return u64(*reinterpret_cast<const u32*>(p));
        case BasicType::Long:
        case BasicType::Double:
            return *reinterpret_cast<const u64*>(p);
        default:
            return std::nullopt;
        }
    };
    m_u.stableStatic = [settled](const JField* f) { return settled(f) != nullptr; };
    m_u.initialized = [this](JClass* c) {
        if (compilingImage || c->id >= m_classes.size())
            return false;
        RClass* r = m_classes[c->id];
        return r && r->init == InitState::Initialized;
    };
}

Vm::~Vm() = default;

void Vm::Trace(std::string_view what) {
    if (m_trace)
        std::fprintf(stderr, "[rift] %.*s\n", int(what.size()), what.data());
}

RClass* Vm::Class(std::string_view name) {
    JClass* c = m_u.Lookup(name);
    return c ? Class(c) : nullptr;
}

RClass* Vm::Class(JClass* c) {
    if (!c)
        return nullptr;
    if (m_classes.size() <= c->id)
        m_classes.resize(usize(c->id) + 1, nullptr);
    if (RClass* rc = m_classes[c->id])
        return rc;
    auto* rc = new RClass();
    rc->dyn = new RClass::Dynamic();
    rc->jc = c;
    m_classes[c->id] = rc;
    if (c->IsInterface()) {
        rc->ifaceIndex = m_ifaceCount++;
        rc->ifaceWord = rc->ifaceIndex / 64;
        rc->ifaceMask = 1ull << (rc->ifaceIndex % 64);
    }
    Link(rc);
    SetInterfaceBits(rc);
    return rc;
}

RClass* Vm::ArrayClass(RClass* component) { return Class(m_u.ArrayOf(component->jc)); }

RClass* Vm::PrimitiveClass(BasicType t) { return Class(m_u.Primitive(t)); }

void Vm::SetInterfaceBits(RClass* rc) {
    std::vector<u64> bits;
    auto add = [&](RClass* i) {
        if (!i)
            return;
        if (bits.size() < i->ifaceWords)
            bits.resize(i->ifaceWords);
        for (u32 w = 0; w < i->ifaceWords; ++w)
            bits[w] |= i->ifaceBits[w];
        if (i->ifaceIndex != ~0u) {
            if (bits.size() <= i->ifaceWord)
                bits.resize(usize(i->ifaceWord) + 1);
            bits[i->ifaceWord] |= i->ifaceMask;
        }
    };
    JClass* c = rc->jc;
    if (rc->ifaceIndex != ~0u)
        add(rc);
    if (c->IsArray()) {
        add(Class(m_u.Lookup("java/lang/Cloneable")));
        add(Class(m_u.Lookup("java/io/Serializable")));
    } else if (!c->isPrimitive) {
        add(rc->super);
        for (JClass* i : c->interfaces)
            add(Class(i));
    }
    rc->ifaceWords = u32(bits.size());
    if (!bits.empty()) {
        rc->ifaceBits = new u64[bits.size()];
        std::copy(bits.begin(), bits.end(), rc->ifaceBits);
    }
}

void Vm::SetDisplay(RClass* rc) {
    if (RClass* s = rc->super) {
        rc->depth = s->depth + 1;
        std::copy(std::begin(s->display), std::end(s->display), std::begin(rc->display));
    }
    if (rc->depth < RClass::DisplayDepth)
        rc->display[rc->depth] = rc;
}

namespace {
RClass::ItableEntry g_emptyItable{nullptr, nullptr, nullptr};

void SetSlot(std::vector<u32>& slots, u32 id, u32 slot) {
    if (slots.size() <= id)
        slots.resize(usize(id) + 4096, Vm::NoSlot);
    slots[id] = slot;
}
} // namespace

void Vm::BuildDispatch(RClass* rc) {
    rc->itable = &g_emptyItable;
    JClass* c = rc->jc;
    if (c->IsArray() || !c->file) {
        if (rc->super) {
            rc->dyn->vtable = rc->super->dyn->vtable;
            rc->dyn->vcalls = rc->super->dyn->vcalls;
        }
        rc->vtableData = rc->dyn->vtable.data();
        rc->vtableSize = u32(rc->dyn->vtable.size());
        rc->vcalls = rc->dyn->vcalls.data();
        return;
    }
    if (c->IsInterface()) {
        for (JMethod& m : c->methods)
            if (!m.IsStatic() && !m.IsPrivate() && m.name != m_u.Names().clinit) {
                SetSlot(m_islot, m.id, u32(rc->dyn->imethods.size()));
                rc->dyn->imethods.push_back(&m);
            }
        return;
    }
    std::vector<JMethod*>& vtable = rc->dyn->vtable;
    if (rc->super)
        vtable = rc->super->dyn->vtable;
    auto package = [&](const JMethod* m) {
        std::string_view n = Sym().Str(m->owner->name);
        return n.substr(0, n.rfind('/') == std::string_view::npos ? 0 : n.rfind('/'));
    };
    // m overrides what a slot holds when that is public or protected, or package-private in m's package; a method
    // may take over several slots, and keeps the first as its own.
    for (JMethod& m : c->methods) {
        if (m.IsStatic() || m.IsPrivate() || m.name == m_u.Names().init || m.name == m_u.Names().clinit)
            continue;
        std::vector<u32>& candidates = m_signatureSlots[u64(m.name.id) << 32 | m.desc.id];
        u32 slot = NoSlot;
        for (u32 s : candidates) {
            if (s >= vtable.size())
                continue;
            const JMethod* held = vtable[s];
            if (held->name != m.name || held->desc != m.desc)
                continue;
            if (!(held->access & (AccPublic | AccProtected)) && package(held) != package(&m))
                continue;
            vtable[s] = &m;
            if (slot == NoSlot)
                slot = s;
        }
        if (slot == NoSlot) {
            slot = u32(vtable.size());
            vtable.push_back(&m);
            if (std::find(candidates.begin(), candidates.end(), slot) == candidates.end())
                candidates.push_back(slot);
        }
        SetSlot(m_vslot, m.id, slot);
    }
    rc->vtableData = vtable.data();
    rc->vtableSize = u32(vtable.size());
    std::vector<void*>& vcalls = rc->dyn->vcalls;
    vcalls.clear();
    for (JMethod* m : vtable)
        vcalls.push_back(reinterpret_cast<void*>(m_interp->GetJit().CallSlot(m)));
    rc->vcalls = vcalls.data();
}

void Vm::EnsureItable(RClass* k, RClass* iface) {
    RClass::Dynamic& d = *k->dyn;
    for (const RClass::ItableEntry& e : d.itableStore)
        if (e.iface == iface)
            return;
    std::vector<JMethod*> methods;
    std::vector<void*> calls;
    methods.reserve(iface->dyn->imethods.size());
    for (JMethod* im : iface->dyn->imethods) {
        JMethod* m = Dispatch(k, im);
        methods.push_back(m && !m->IsAbstract() ? m : nullptr);
        calls.push_back(methods.back() ? reinterpret_cast<void*>(m_interp->GetJit().CallSlot(methods.back())) : nullptr);
    }
    d.itableMethods.push_back(std::move(methods));
    d.itableCalls.push_back(std::move(calls));
    if (!d.itableStore.empty())
        d.itableStore.pop_back();
    d.itableStore.push_back({iface, d.itableMethods.back().data(), d.itableCalls.back().data()});
    d.itableStore.push_back({nullptr, nullptr, nullptr});
    // Compiled code walks the table without the VM lock, so each version is a fresh array, and old ones stay.
    auto* table = new RClass::ItableEntry[d.itableStore.size()];
    std::copy(d.itableStore.begin(), d.itableStore.end(), table);
    std::atomic_ref(k->itable).store(table, std::memory_order_release);
}

bool Vm::Link(RClass* rc) {
    JClass* c = rc->jc;
    if (c->isPrimitive) {
        rc->isPrimitive = true;
        rc->elemType = c->elementType;
        rc->init = InitState::Initialized;
        return true;
    }
    if (c->IsArray()) {
        rc->isArray = true;
        rc->component = Class(c->component);
        rc->elemType = c->component->isPrimitive ? c->component->elementType : BasicType::Object;
        rc->elemShift = ElementShift(rc->elemType);
        rc->super = Class(m_u.Object());
        rc->init = InitState::Initialized;
        SetDisplay(rc);
        BuildDispatch(rc);
        return true;
    }
    rc->super = c->super ? Class(c->super) : nullptr;
    SetDisplay(rc);
    BuildDispatch(rc);
    u32 size = rc->super ? rc->super->fieldEnd : ObjectHeaderSize;
    if (rc->super)
        rc->dyn->refOffsets = rc->super->dyn->refOffsets;
    if (m_fieldOffsets.size() < m_u.FieldCount() + 1)
        m_fieldOffsets.resize(usize(m_u.FieldCount()) + 1024, NoIndex);
    u32 staticSize = 0;
    auto place = [&](JField& f, u32 width) {
        if (m_fieldOffsets.size() <= f.id)
            m_fieldOffsets.resize(usize(f.id) + 1024, NoIndex);
        u32& cursor = f.IsStatic() ? staticSize : size;
        cursor = (cursor + width - 1) & ~(width - 1);
        m_fieldOffsets[f.id] = cursor;
        if (IsReference(f.type))
            (f.IsStatic() ? rc->dyn->staticRefOffsets : rc->dyn->refOffsets).push_back(cursor);
        cursor += width;
    };
    // Small fields first fill the space up to the next 8 bytes, such as the 4 bytes after the header.
    std::vector<bool> placed(c->fields.size());
    for (u32 width : {4u, 2u, 1u})
        for (usize i = 0; i < c->fields.size(); ++i) {
            JField& f = c->fields[i];
            u32 at = (size + width - 1) & ~(width - 1);
            if (!f.IsStatic() && FieldSize(f.type) == width && size % 8 && at + width <= ((size + 7) & ~7u)) {
                place(f, width);
                placed[i] = true;
            }
        }
    for (u32 width : {8u, 4u, 2u, 1u})
        for (usize i = 0; i < c->fields.size(); ++i)
            if (!placed[i] && FieldSize(c->fields[i].type) == width)
                place(c->fields[i], width);
    rc->fieldEnd = size;
    size = (size + 7) & ~7u;
    if (c->name == m_u.Names().javaLangClass) {
        m_mirrorSlot = size;
        size += 8;
    } else if (Sym().Str(c->name) == "jdk/internal/reflect/ConstantPool") {
        m_poolSlot = size;
        size += 8;
    }
    rc->refOffsets = rc->dyn->refOffsets;
    rc->staticRefOffsets = rc->dyn->staticRefOffsets;
    rc->instanceSize = size;
    if (size > ((rc->fieldEnd + 7) & ~7u))
        rc->fieldEnd = size;
    rc->statics = static_cast<u8*>(std::calloc(1, std::max(staticSize, 8u)));
    rc->refKind = rc->super ? rc->super->refKind : RefKind::None;
    std::string_view name = Sym().Str(c->name);
    if (name.starts_with("java/lang/ref/")) {
        if (name == "java/lang/ref/SoftReference")
            rc->refKind = RefKind::Soft;
        else if (name == "java/lang/ref/WeakReference")
            rc->refKind = RefKind::Weak;
        else if (name == "java/lang/ref/PhantomReference")
            rc->refKind = RefKind::Phantom;
        else if (name == "java/lang/ref/FinalReference")
            rc->refKind = RefKind::Final;
        else if (name == "java/lang/ref/Reference") {
            JField* referent = FindField(c, "referent");
            JField* discovered = FindField(c, "discovered");
            if (referent && discovered) {
                m_referentOffset = m_fieldOffsets[referent->id];
                m_discoveredOffset = m_fieldOffsets[discovered->id];
            }
        }
    }
    return true;
}

void Vm::InitStatics(RClass* rc) {
    JClass* c = rc->jc;
    if (!c->file)
        return;
    const ConstantPool& cp = c->file->pool;
    VmThread& t = *CurrentThread;
    for (JField& f : c->fields) {
        if (!f.IsStatic() || !f.info || !f.info->constantValue)
            continue;
        u16 i = f.info->constantValue;
        u8* p = rc->statics + m_fieldOffsets[f.id];
        switch (f.type) {
        case BasicType::Long:
            *reinterpret_cast<i64*>(p) = cp.Long(i);
            break;
        case BasicType::Double:
            *reinterpret_cast<f64*>(p) = cp.Double(i);
            break;
        case BasicType::Float:
            *reinterpret_cast<f32*>(p) = cp.Float(i);
            break;
        case BasicType::Object:
            *reinterpret_cast<Object**>(p) = ConstantString(t, cp.String(i));
            break;
        case BasicType::Boolean:
        case BasicType::Byte:
            *p = u8(cp.Int(i));
            break;
        case BasicType::Char:
        case BasicType::Short:
            *reinterpret_cast<u16*>(p) = u16(cp.Int(i));
            break;
        default:
            *reinterpret_cast<i32*>(p) = cp.Int(i);
            break;
        }
    }
}

bool Vm::Initialize(VmThread& t, RClass* c) {
    while (true) {
        if (c->init == InitState::Initialized)
            return true;
        if (c->init == InitState::Erroneous)
            return Throw(t, "java/lang/NoClassDefFoundError", std::format("Could not initialize class {}", c->Name()));
        if (c->init == InitState::Initializing) {
            if (c->initThread == &t)
                return true;
            m_threadsCv.wait(m_lock);
            continue;
        }
        break;
    }
    c->init = InitState::Initializing;
    c->initThread = &t;
    auto fail = [&] {
        c->init = InitState::Erroneous;
        c->initThread = nullptr;
        m_threadsCv.notify_all();
        return false;
    };
    if (c->super && !c->jc->IsInterface() && !Initialize(t, c->super))
        return fail();
    InitStatics(c);
    if (t.exception)
        return fail();
    if (JMethod* clinit = c->jc->DeclaredMethod(m_u.Names().clinit, Sym().Intern("()V"))) {
        if (m_trace)
            Trace(std::format("init {}", c->Name()));
        Call(t, clinit, nullptr, 0);
        if (t.exception) {
            Object* e = t.exception;
            RClass* error = Class("java/lang/Error");
            if (!IsAssignable(e->klass, error)) {
                t.exception = nullptr;
                RootScope roots(t);
                roots(e);
                RClass* eiie = Class("java/lang/ExceptionInInitializerError");
                Object* wrapped = roots(New(t, eiie));
                Call(t, Method("java/lang/ExceptionInInitializerError", "<init>", "(Ljava/lang/Throwable;)V"),
                     {Ret(wrapped), Ret(e)});
                if (!t.exception)
                    t.exception = wrapped;
            }
            return fail();
        }
    }
    c->initThread = nullptr;
    std::atomic_ref(c->init).store(InitState::Initialized, std::memory_order_release);
    m_natives->OnInitialized(t, c);
    m_threadsCv.notify_all();
    return true;
}

bool Vm::IsAssignable(RClass* from, RClass* to) {
    if (from == to || to == wk.object || from->lastSuper == to)
        return true;
    if (UsesDisplay(to))
        return from->display[to->depth] == to;
    if (to->ifaceIndex != ~0u && from->ifaceBits)
        return to->ifaceWord < from->ifaceWords && (from->ifaceBits[to->ifaceWord] & to->ifaceMask);
    auto it = from->dyn->assignable.find(to);
    bool r;
    if (it != from->dyn->assignable.end()) {
        r = it->second;
    } else {
        r = m_u.IsAssignable(from->jc, to->jc);
        from->dyn->assignable.emplace(to, r);
    }
    if (r)
        from->lastSuper = to;
    return r;
}

bool Vm::IsInstance(Object* o, RClass* c) { return o && IsAssignable(o->klass, c); }

u32 Vm::FieldOffset(JField* f) {
    Class(f->owner);
    return m_fieldOffsets[f->id];
}

u8* Vm::StaticAddress(JField* f) {
    RClass* c = Class(f->owner);
    return c->statics + m_fieldOffsets[f->id];
}

JField* Vm::FindField(JClass* c, std::string_view name, std::string_view desc) {
    for (JClass* k = c; k; k = k->super)
        for (JField& f : k->fields)
            if (Sym().Str(f.name) == name && (desc.empty() || Sym().Str(f.desc) == desc))
                return &f;
    return nullptr;
}

JMethod* Vm::FindMethod(JClass* c, std::string_view name, std::string_view desc) {
    Symbol n = Sym().Intern(name), d = Sym().Intern(desc);
    for (JClass* k = c; k; k = k->super)
        if (JMethod* m = k->DeclaredMethod(n, d))
            return m;
    return c ? m_u.ResolveMethod(c, n, d) : nullptr;
}

JMethod* Vm::Method(std::string_view owner, std::string_view name, std::string_view desc) {
    JClass* c = m_u.Lookup(owner);
    return c ? FindMethod(c, name, desc) : nullptr;
}

JMethod* Vm::Dispatch(RClass* receiver, JMethod* resolved) {
    // A slot holds the same method only in subclasses of the resolved method's class.
    if (u32 s = VSlot(resolved); s < receiver->vtableSize) {
        JMethod* m = receiver->vtableData[s];
        if (!m->IsAbstract() && m->name == resolved->name && m->desc == resolved->desc)
            return m;
    }
    auto it = receiver->dyn->dispatch.find(resolved);
    if (it != receiver->dyn->dispatch.end())
        return it->second;
    JMethod* m = m_u.LookupVirtual(receiver->jc, resolved);
    receiver->dyn->dispatch.emplace(resolved, m);
    return m;
}

// Callable without the VM lock: small objects come from the thread's buffer, and only the rest take the lock.
void* Vm::Allocate(VmThread& t, usize bytes) {
    if (&t == CurrentThread)
        if (void* p = m_heap->AllocateLocal(t, bytes))
            return p;
    VmScope scope(t);
    void* p = m_heap->Allocate(bytes);
    if (!p)
        Throw(t, "java/lang/OutOfMemoryError", "Java heap space");
    return p;
}

Object* Vm::New(VmThread& t, RClass* c) {
    void* p = Allocate(t, c->instanceSize);
    if (!p)
        return nullptr;
    auto* o = static_cast<Object*>(p);
    o->klass = c;
    return o;
}

Array* Vm::NewArray(VmThread& t, RClass* arrayClass, i32 length) {
    if (length < 0) {
        Throw(t, "java/lang/NegativeArraySizeException", std::to_string(length));
        return nullptr;
    }
    // HotSpot's limit: the largest length whose array still fits a 32-bit word count after its header.
    if (length > 0x7FFFFFFF - 2) {
        Throw(t, "java/lang/OutOfMemoryError", "Requested array size exceeds VM limit");
        return nullptr;
    }
    usize bytes = ArrayHeaderSize + (usize(length) << arrayClass->elemShift);
    void* p = Allocate(t, bytes);
    if (!p)
        return nullptr;
    auto* a = static_cast<Array*>(p);
    a->klass = arrayClass;
    a->length = length;
    return a;
}

u32 Vm::ObjectSize(Object* o) const {
    RClass* c = o->klass;
    if (c->isArray)
        return u32((ArrayHeaderSize + (usize(static_cast<Array*>(o)->length) << c->elemShift) + 7) & ~usize(7));
    return c->instanceSize;
}

Object* Vm::Clone(VmThread& t, Object* o) {
    u32 size = ObjectSize(o);
    void* p = Allocate(t, size);
    if (!p)
        return nullptr;
    std::memcpy(p, o, size);
    auto* c = static_cast<Object*>(p);
    c->flags = 0;
    return c;
}

Object* Vm::NewString(VmThread& t, std::u16string_view chars) {
    static u32 valueOffset = 0, coderOffset = 0;
    if (!valueOffset) {
        valueOffset = FieldOffset(FindField(wk.string->jc, "value"));
        coderOffset = FieldOffset(FindField(wk.string->jc, "coder"));
    }
    bool latin1 = std::all_of(chars.begin(), chars.end(), [](char16_t c) { return c < 256; });
    RootScope roots(t);
    Array* value = static_cast<Array*>(roots(NewArray(t, wk.byteArray, i32(chars.size() * (latin1 ? 1 : 2)))));
    if (!value)
        return nullptr;
    if (latin1) {
        for (usize i = 0; i < chars.size(); ++i)
            value->Data()[i] = u8(chars[i]);
    } else {
        std::memcpy(value->Data(), chars.data(), chars.size() * 2);
    }
    Object* s = New(t, wk.string);
    if (!s)
        return nullptr;
    s->At<Object*>(valueOffset) = value;
    s->At<u8>(coderOffset) = latin1 ? 0 : 1;
    return s;
}

Object* Vm::NewStringUtf8(VmThread& t, std::string_view utf8) { return NewString(t, DecodeUtf8(utf8)); }

std::u16string Vm::StringChars(Object* s) {
    static u32 valueOffset = 0, coderOffset = 0;
    if (!valueOffset) {
        valueOffset = FieldOffset(FindField(wk.string->jc, "value"));
        coderOffset = FieldOffset(FindField(wk.string->jc, "coder"));
    }
    if (!s)
        return u"null";
    auto* value = s->At<Array*>(valueOffset);
    if (!value)
        return {};
    std::u16string out;
    if (s->At<u8>(coderOffset) == 0) {
        out.resize(value->length);
        for (i32 i = 0; i < value->length; ++i)
            out[i] = value->Data()[i];
    } else {
        out.resize(value->length / 2);
        std::memcpy(out.data(), value->Data(), out.size() * 2);
    }
    return out;
}

std::string Vm::StringUtf8(Object* s) { return EncodeUtf8(StringChars(s)); }

namespace {

std::string DottedName(std::string_view internal) {
    std::string s(internal);
    std::replace(s.begin(), s.end(), '/', '.');
    return s;
}

} // namespace

// "module java.base of loader 'bootstrap'", "unnamed module of loader 'app'" or "... of loader com.x.L @1b6d3586".
static std::string ClassPlace(Vm& vm, VmThread& t, RClass* c) {
    while (c->isArray)
        c = c->component;
    if (c->isPrimitive)
        return "module java.base of loader 'bootstrap'";
    Object* mirror = vm.Mirror(t, c);
    auto call = [&](const char* owner, const char* name, const char* desc, Object* self) -> Object* {
        JMethod* m = vm.Method(owner, name, desc);
        if (!m || t.exception)
            return nullptr;
        auto* r = reinterpret_cast<Object*>(vm.Call(t, m, {reinterpret_cast<u64>(self)}));
        return t.exception ? nullptr : r;
    };
    std::string place = "unnamed module";
    if (Object* module = call("java/lang/Class", "getModule", "()Ljava/lang/Module;", mirror))
        if (Object* name = call("java/lang/Module", "getName", "()Ljava/lang/String;", module))
            place = "module " + vm.StringUtf8(name);
    Object* loader = call("java/lang/Class", "getClassLoader0", "()Ljava/lang/ClassLoader;", mirror);
    if (!loader)
        return place + " of loader 'bootstrap'";
    std::string_view kind = loader->klass->Name();
    Object* name = call("java/lang/ClassLoader", "getName", "()Ljava/lang/String;", loader);
    if (kind == "jdk/internal/loader/ClassLoaders$AppClassLoader" ||
        kind == "jdk/internal/loader/ClassLoaders$PlatformClassLoader")
        return place + " of loader '" + (name ? vm.StringUtf8(name) : DottedName(kind)) + "'";
    JMethod* hash = vm.Method("java/lang/System", "identityHashCode", "(Ljava/lang/Object;)I");
    u32 h = hash ? u32(vm.Call(t, hash, {reinterpret_cast<u64>(loader)})) : 0;
    return place + " of loader " + (name ? "'" + vm.StringUtf8(name) + "'" : DottedName(kind)) +
           std::format(" @{:x}", h);
}

std::string Vm::CastMessage(VmThread& t, RClass* from, RClass* to) {
    std::string a = DottedName(from->Name()), b = DottedName(to->Name());
    std::string message = "class " + a + " cannot be cast to class " + b;
    Object* pending = t.exception;
    t.exception = nullptr;
    std::string pa = ClassPlace(*this, t, from), pb = ClassPlace(*this, t, to);
    bool failed = t.exception != nullptr;
    t.exception = pending;
    if (failed)
        return message;
    if (pa == pb)
        return message + " (" + a + " and " + b + " are in " + pa + ")";
    return message + " (" + a + " is in " + pa + "; " + b + " is in " + pb + ")";
}

bool Vm::IsInterned(Object* s) {
    auto it = m_interned.find(StringChars(s));
    return it != m_interned.end() && m_internedStrings[it->second] == s;
}

HeapArchive* Vm::Archive(VmThread& t) {
    if (m_archive)
        return m_archive->Ready() ? m_archive.get() : nullptr;
    if (m_heapBytes.empty() || m_archiveFailed)
        return nullptr;
    m_archive = std::make_unique<HeapArchive>();
    std::string why;
    if (!m_archive->Restore(*this, t, m_heapBytes, why)) {
        // The library builds what the archive would have held, as it does without one.
        std::fprintf(stderr, "rift: heap archive not used: %s\n", why.c_str());
        m_archive.reset();
        m_archiveFailed = true;
        return nullptr;
    }
    BootMark("heap archive");
    return m_archive.get();
}

Object* Vm::Intern(VmThread& t, Object* s) {
    VmScope scope(t);
    std::u16string key = StringChars(s);
    auto it = m_interned.find(key);
    if (it != m_interned.end())
        return m_internedStrings[it->second];
    m_interned.emplace(std::move(key), u32(m_internedStrings.size()));
    m_internedStrings.push_back(s);
    return s;
}

SlotStack::~SlotStack() {
    if (m_data)
        VirtualMemory::Release(reinterpret_cast<u8*>(m_data));
}

void SlotStack::resize(usize slots) {
    if (slots <= m_size)
        return;
    bool watched = false;
    u8* p = VirtualMemory::Reserve(slots * sizeof(u64), false, watched);
    if (!p || !VirtualMemory::Commit(p, slots * sizeof(u64))) {
        std::fprintf(stderr, "rift: cannot reserve a thread stack\n");
        std::abort();
    }
    if (m_data) {
        std::memcpy(p, m_data, m_size * sizeof(u64));
        VirtualMemory::Release(reinterpret_cast<u8*>(m_data));
    }
    m_data = reinterpret_cast<u64*>(p);
    m_size = slots;
}

Object* Vm::ConstantString(VmThread& t, Symbol sym) {
    if (m_constantStrings.size() <= sym.id)
        m_constantStrings.resize(usize(sym.id) + 1024, nullptr);
    if (Object* s = m_constantStrings[sym.id])
        return s;
    std::u16string chars = DecodeUtf8(Sym().Str(sym));
    auto it = m_interned.find(chars);
    Object* s;
    if (it != m_interned.end()) {
        s = m_internedStrings[it->second];
    } else {
        Heap::PermanentScope permanent(*m_heap);
        s = NewString(t, chars);
        if (!s)
            return nullptr;
        m_interned.emplace(std::move(chars), u32(m_internedStrings.size()));
        m_internedStrings.push_back(s);
    }
    m_heap->PinForever(s);
    m_constantStrings[sym.id] = s;
    return s;
}

Object* Vm::Mirror(VmThread& t, RClass* c) {
    if (c->mirror)
        return c->mirror;
    RootScope roots(t);
    Heap::PermanentScope permanent(*m_heap);
    Object* m = roots(New(t, wk.klass));
    if (!m)
        return nullptr;
    m_heap->PinForever(m);
    m->At<RClass*>(m_mirrorSlot) = c;
    static JField *componentType, *primitive, *modifiers, *accessFlags, *classLoader;
    if (!componentType) {
        componentType = FindField(wk.klass->jc, "componentType");
        primitive = FindField(wk.klass->jc, "primitive");
        modifiers = FindField(wk.klass->jc, "modifiers");
        accessFlags = FindField(wk.klass->jc, "classFileAccessFlags");
        classLoader = FindField(wk.klass->jc, "classLoader");
    }
    if (c->isArray)
        m->At<Object*>(FieldOffset(componentType)) = Mirror(t, c->component);
    if (primitive)
        m->At<u8>(FieldOffset(primitive)) = c->isPrimitive;
    u16 mods = c->jc->access;
    if (c->jc->file)
        for (const InnerClass& ic : c->jc->file->innerClasses)
            if (ic.inner == c->jc->name)
                mods = ic.access;
    if (c->isArray)
        mods = u16((c->component->mirror ? c->component->jc->access : AccPublic) & (AccPublic | AccPrivate | AccProtected)) |
               AccFinal | AccAbstract;
    if (c->isPrimitive)
        mods = AccPublic | AccFinal | AccAbstract;
    if (modifiers)
        m->At<u16>(FieldOffset(modifiers)) = u16(mods & ~AccSuper);
    if (accessFlags)
        m->At<u16>(FieldOffset(accessFlags)) = c->jc->access;
    RClass* element = c;
    while (element->isArray)
        element = element->component;
    if (classLoader && m_systemLoader && element->jc->file && !m_cp.IsLibraryClass(element->jc->name))
        m->At<Object*>(FieldOffset(classLoader)) = m_systemLoader;
    m_natives->OnMirrorCreated(t, c, m);
    // Published complete: Object.getClass reads it without the VM lock.
    std::atomic_ref(c->mirror).store(m, std::memory_order_release);
    return m;
}

RClass* Vm::FromMirror(Object* mirror) { return mirror ? mirror->At<RClass*>(m_mirrorSlot) : nullptr; }

bool Vm::Throw(VmThread& t, std::string_view className, std::string_view message) {
    VmScope scope(t);
    if (m_trace)
        Trace(std::format("throw {} {}", className, message));
    Object* pending = t.exception;
    t.exception = nullptr;
    RClass* c = Class(className);
    if (!c || !Initialize(t, c)) {
        std::fprintf(stderr, "rift: cannot create %.*s: %.*s\n", int(className.size()), className.data(),
                     int(message.size()), message.data());
        if (!t.exception)
            t.exception = pending;
        return false;
    }
    RootScope roots(t);
    Object* e = roots(New(t, c));
    Object* msg = message.empty() ? nullptr : roots(NewStringUtf8(t, message));
    JMethod* init = msg ? FindMethod(c->jc, "<init>", "(Ljava/lang/String;)V") : FindMethod(c->jc, "<init>", "()V");
    if (init && init->owner == c->jc) {
        if (msg)
            Call(t, init, {Ret(e), Ret(msg)});
        else
            Call(t, init, {Ret(e)});
    } else {
        Call(t, FindMethod(c->jc, "<init>", "()V"), {Ret(e)});
    }
    if (!t.exception)
        t.exception = e;
    return false;
}

bool Vm::ThrowObject(VmThread& t, Object* e) {
    t.exception = e;
    return false;
}

u64 Vm::Call(VmThread& t, JMethod* m, std::initializer_list<u64> args) {
    return Call(t, m, args.begin(), u32(args.size()));
}

u64 Vm::Call(VmThread& t, JMethod* m, const u64* args, u32 count) {
    if (!m) {
        Throw(t, "java/lang/NoSuchMethodError", "runtime call target missing");
        return 0;
    }
    return m_interp->Invoke(t, m, args, count);
}

namespace {

// Identity hashes come from a per-thread xorshift sequence.
u32 NextHash() {
    static std::atomic<u32> seeds{0x9e3779b9};
    thread_local u32 seed = seeds.fetch_add(0x632be5ab) | 1;
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return ((seed >> 10) & (HashMask >> HashShift)) | 1;
}

void Pause() { _mm_pause(); }

} // namespace

u32 Vm::IdentityHash(Object* o) {
    std::atomic_ref<u32> word(o->flags);
    while (true) {
        u32 f = word.load(std::memory_order_relaxed);
        if (!(f & LockBit)) {
            if (f & HashMask)
                return (f & HashMask) >> HashShift;
            if (word.compare_exchange_weak(f, f | (NextHash() << HashShift), std::memory_order_relaxed))
                return (word.load(std::memory_order_relaxed) & HashMask) >> HashShift;
            continue;
        }
        if (!(f & InflatedBit)) {
            Inflate(*CurrentThread, o);
            continue;
        }
        Monitor* m = MonitorAt((f & MonitorMask) >> MonitorShift);
        std::atomic_ref<u32> hash(m->hash);
        u32 h = hash.load();
        if (!h) {
            u32 fresh = NextHash();
            h = hash.compare_exchange_strong(h, fresh) ? fresh : h;
        }
        return h;
    }
}

VmScope::VmScope(VmThread& t) : m_t(t), m_entered(t.state.load(std::memory_order_relaxed) == u32(ThreadState::InJava)) {
    if (m_entered)
        t.vm->Lock().lock();
}

VmScope::~VmScope() {
    if (m_entered)
        m_t.vm->Lock().EnterJava(m_t);
}

JavaScope::JavaScope(VmThread& t) : m_t(t), m_left(t.state.load(std::memory_order_relaxed) == u32(ThreadState::InVm)) {
    if (m_left)
        t.vm->Lock().EnterJava(t);
}

JavaScope::~JavaScope() {
    if (m_left)
        m_t.vm->Lock().lock();
}

void Vm::PollSlow(VmThread& t) {
    CaptureThreadState(t);
    t.state.store(u32(ThreadState::Safe));
    LeaveSafe(t, ThreadState::InJava);
}

ThreadState Vm::EnterSafe(VmThread& t) {
    auto prev = ThreadState(t.state.load(std::memory_order_relaxed));
    if (prev == ThreadState::InVm) {
        m_lock.unlock();
    } else if (prev == ThreadState::InJava) {
        CaptureThreadState(t);
        t.state.store(u32(ThreadState::Safe));
    }
    return prev;
}

void Vm::LeaveSafe(VmThread& t, ThreadState prev) {
    if (prev == ThreadState::InVm) {
        m_lock.lock();
        return;
    }
    if (prev != ThreadState::InJava)
        return;
    while (true) {
        t.state.store(u32(ThreadState::InJava));
        if (!m_safepoint.load())
            return;
        t.state.store(u32(ThreadState::Safe));
        for (u32 seen; (seen = m_safepoint.load()) != 0;)
            WaitOnAddress(&m_safepoint, &seen, sizeof(seen), INFINITE);
    }
}

void Vm::StopTheWorld() {
    if (m_stopDepth++)
        return;
    m_safepoint.store(1);
    VmThread* self = CurrentThread;
    for (auto& t : m_threads) {
        if (t.get() == self)
            continue;
        for (u32 i = 0; t->state.load() == u32(ThreadState::InJava); ++i) {
            if (i < 256)
                Pause();
            else if (i < 4096)
                SwitchToThread();
            else
                Sleep(1);
        }
    }
}

void Vm::ResumeTheWorld() {
    if (--m_stopDepth)
        return;
    m_safepoint.store(0);
    WakeByAddressAll(&m_safepoint);
}

Monitor* Vm::NewMonitor() {
    std::lock_guard lock(m_monitorMu);
    u32 index;
    if (!m_freeMonitors.empty()) {
        index = m_freeMonitors.back();
        m_freeMonitors.pop_back();
    } else {
        index = m_monitorCount++;
        if (index >= MonitorChunk * MonitorChunks) {
            std::fprintf(stderr, "rift: too many monitors\n");
            std::abort();
        }
        std::atomic<Monitor*>& chunk = m_monitorChunks[index / MonitorChunk];
        if (!chunk.load(std::memory_order_relaxed))
            chunk.store(new Monitor[MonitorChunk], std::memory_order_release);
    }
    Monitor* m = MonitorAt(index);
    m->index = index;
    return m;
}

void Vm::FreeMonitor(Monitor* m) {
    m->owner.store(nullptr, std::memory_order_relaxed);
    m->count = 0;
    m->hash = 0;
    m->users = 0;
    m->object = nullptr;
    std::lock_guard lock(m_monitorMu);
    m_freeMonitors.push_back(m->index);
}

// Moves o's lock word into a fresh monitor; false when the word changed meanwhile, for the caller to look again.
bool Vm::Inflate(VmThread&, Object* o) {
    std::atomic_ref<u32> word(o->flags);
    u32 f = word.load();
    if ((f & LockBit) && (f & InflatedBit))
        return true;
    Monitor* m = NewMonitor();
    m->object = o;
    if (f & LockBit) {
        u32 owner = (f & OwnerMask) >> OwnerShift;
        m->owner.store(owner < m_threadIndex.size() ? m_threadIndex[owner] : nullptr, std::memory_order_relaxed);
        m->count = ((f & CountMask) >> CountShift) + 1;
    } else {
        m->hash = (f & HashMask) >> HashShift;
    }
    u32 inflated = (f & ~LockWordMask) | LockBit | InflatedBit | (m->index << MonitorShift);
    if (word.compare_exchange_strong(f, inflated))
        return true;
    FreeMonitor(m);
    return false;
}

// The monitor of o, inflating its lock word first; when owned, the caller must hold the lock.
Monitor* Vm::Inflated(VmThread& t, Object* o, bool owned) {
    std::atomic_ref<u32> word(o->flags);
    while (true) {
        u32 f = word.load();
        if ((f & LockBit) && (f & InflatedBit))
            return MonitorAt((f & MonitorMask) >> MonitorShift);
        if (owned && (!(f & LockBit) || (f & OwnerMask) != t.index << OwnerShift))
            return nullptr;
        Inflate(t, o);
    }
}

void Vm::MonitorEnter(VmThread& t, Object* o) {
    std::atomic_ref<u32> word(o->flags);
    const u32 me = t.index << OwnerShift;
    for (u32 spins = 0;;) {
        u32 f = word.load(std::memory_order_relaxed);
        if (!(f & LockBit)) {
            if (f & HashMask) {
                Inflate(t, o);
                continue;
            }
            if (word.compare_exchange_weak(f, f | LockBit | me, std::memory_order_acquire))
                return;
            continue;
        }
        if (!(f & InflatedBit)) {
            if ((f & OwnerMask) == me) {
                if ((f & CountMask) != CountMask) {
                    if (word.compare_exchange_weak(f, f + (1u << CountShift), std::memory_order_relaxed))
                        return;
                    continue;
                }
                Inflate(t, o);
                continue;
            }
            if (++spins < 100) {
                Pause();
                continue;
            }
            Inflate(t, o);
            continue;
        }
        Monitor* m = MonitorAt((f & MonitorMask) >> MonitorShift);
        std::unique_lock lock(m->mu);
        VmThread* owner = m->owner.load(std::memory_order_relaxed);
        if (!owner) {
            m->owner.store(&t, std::memory_order_relaxed);
            m->count = 1;
            return;
        }
        if (owner == &t) {
            ++m->count;
            return;
        }
        ++m->users;
        ThreadState prev = EnterSafe(t);
        while (m->owner.load(std::memory_order_relaxed))
            m->entry.wait(lock);
        m->owner.store(&t, std::memory_order_relaxed);
        m->count = 1;
        --m->users;
        lock.unlock();
        LeaveSafe(t, prev);
        return;
    }
}

bool Vm::MonitorExit(VmThread& t, Object* o) {
    std::atomic_ref<u32> word(o->flags);
    const u32 me = t.index << OwnerShift;
    while (true) {
        u32 f = word.load(std::memory_order_relaxed);
        if (!(f & LockBit))
            return false;
        if (!(f & InflatedBit)) {
            if ((f & OwnerMask) != me)
                return false;
            u32 next = (f & CountMask) ? f - (1u << CountShift) : f & ~LockWordMask;
            if (word.compare_exchange_weak(f, next, std::memory_order_release))
                return true;
            continue;
        }
        Monitor* m = MonitorAt((f & MonitorMask) >> MonitorShift);
        std::lock_guard lock(m->mu);
        if (m->owner.load(std::memory_order_relaxed) != &t)
            return false;
        if (--m->count == 0) {
            m->owner.store(nullptr, std::memory_order_relaxed);
            if (m->users)
                m->entry.notify_all();
        }
        return true;
    }
}

bool Vm::HoldsLock(VmThread& t, Object* o) {
    u32 f = std::atomic_ref<u32>(o->flags).load();
    if (!(f & LockBit))
        return false;
    if (!(f & InflatedBit))
        return (f & OwnerMask) == t.index << OwnerShift;
    return MonitorAt((f & MonitorMask) >> MonitorShift)->owner.load() == &t;
}

bool Vm::Wait(VmThread& t, Object* o, i64 millis) {
    Monitor* m = Inflated(t, o, true);
    if (!m || m->owner.load() != &t)
        return Throw(t, "java/lang/IllegalMonitorStateException", "current thread is not owner");
    if (t.interrupted) {
        ClearInterrupt(t);
        return Throw(t, "java/lang/InterruptedException");
    }
    {
        std::unique_lock lock(m->mu);
        u32 count = m->count;
        m->owner.store(nullptr, std::memory_order_relaxed);
        m->count = 0;
        ++m->users;
        m->entry.notify_all();
        t.blockedMu = &m->mu;
        t.blockedOn = &m->waiters;
        SetThreadStatus(t.javaThread, millis > 0 ? ThreadStatus::TimedObjectWait : ThreadStatus::ObjectWait);
        ThreadState prev = EnterSafe(t);
        if (!t.interrupted) {
            if (millis > 0)
                m->waiters.wait_for(lock, std::chrono::milliseconds(millis));
            else
                m->waiters.wait(lock);
        }
        t.blockedOn = nullptr;
        t.blockedMu = nullptr;
        while (m->owner.load(std::memory_order_relaxed))
            m->entry.wait(lock);
        m->owner.store(&t, std::memory_order_relaxed);
        m->count = count;
        --m->users;
        SetThreadStatus(t.javaThread, ThreadStatus::Runnable);
        lock.unlock();
        LeaveSafe(t, prev);
    }
    if (t.interrupted) {
        ClearInterrupt(t);
        return Throw(t, "java/lang/InterruptedException");
    }
    return true;
}

bool Vm::Notify(VmThread& t, Object* o, bool all) {
    u32 f = std::atomic_ref<u32>(o->flags).load();
    if ((f & LockBit) && !(f & InflatedBit) && (f & OwnerMask) == t.index << OwnerShift)
        return true; // nobody waits on a thin lock
    if (!(f & LockBit) || MonitorAt((f & MonitorMask) >> MonitorShift)->owner.load() != &t)
        return Throw(t, "java/lang/IllegalMonitorStateException", "current thread is not owner");
    Monitor* m = MonitorAt((f & MonitorMask) >> MonitorShift);
    std::lock_guard lock(m->mu);
    if (all)
        m->waiters.notify_all();
    else
        m->waiters.notify_one();
    return true;
}

void Vm::ClearInterrupt(VmThread& t) {
    t.interrupted = false;
    static JField* field = FindField(wk.thread->jc, "interrupted");
    if (t.javaThread && field)
        std::atomic_ref<u8>(t.javaThread->At<u8>(FieldOffset(field))).store(0);
}

void Vm::SetThreadStatus(Object* javaThread, i32 status) {
    static JField* holder = FindField(wk.thread->jc, "holder");
    static JField* field = FindField(m_u.Lookup("java/lang/Thread$FieldHolder"), "threadStatus");
    if (!javaThread || !holder || !field)
        return;
    if (Object* h = javaThread->At<Object*>(FieldOffset(holder)))
        std::atomic_ref<i32>(h->At<i32>(FieldOffset(field))).store(status);
}

void Vm::Interrupt(VmThread& target) {
    target.interrupted = true;
    if (std::condition_variable_any* cv = target.blockedOn.load()) {
        if (std::mutex* mu = target.blockedMu) {
            std::lock_guard lock(*mu);
            cv->notify_all();
        } else {
            cv->notify_all();
        }
    }
}

// After a collection: monitors follow their objects, and those of dead objects or that nobody uses go back to the
// lock word.
void Vm::DeflateMonitors(const std::function<Object*(Object*)>& forward) {
    for (u32 i = 1; i < m_monitorCount; ++i) {
        Monitor* m = MonitorAt(i);
        if (!m->object)
            continue;
        Object* o = forward(m->object);
        std::unique_lock lock(m->mu, std::try_to_lock);
        if (!lock.owns_lock()) {
            if (o)
                m->object = o;
            continue;
        }
        if (!o) {
            if (!m->users && !m->owner.load()) {
                lock.unlock();
                FreeMonitor(m);
            }
            continue;
        }
        m->object = o;
        if (m->users || m->owner.load())
            continue;
        u32& f = o->flags;
        f = (f & ~LockWordMask) | (m->hash << HashShift);
        lock.unlock();
        FreeMonitor(m);
    }
}

void Vm::YieldLock(VmThread& t) {
    m_lock.LetIn(t);
}

VmThread* Vm::NewThread(usize slots) {
    auto t = std::make_unique<VmThread>();
    t->vm = this;
    t->stack.resize(slots);
    VmThread* p = t.get();
    u32 index = 1;
    while (index < m_threadIndex.size() && m_threadIndex[index])
        ++index;
    if (index == m_threadIndex.size()) {
        std::fprintf(stderr, "rift: too many threads\n");
        std::abort();
    }
    m_threadIndex[index] = p;
    p->index = index;
    m_threads.push_back(std::move(t));
    ++m_startedThreads;
    m_peakThreads = std::max(m_peakThreads, u32(m_threads.size()));
    return p;
}

void Vm::ForEachThread(const std::function<void(VmThread&)>& f) {
    for (auto& t : m_threads)
        f(*t);
}

void Vm::ThreadExited(VmThread* t) {
    m_threadIndex[t->index] = nullptr;
    std::erase_if(m_threads, [&](const auto& p) { return p.get() == t; });
    m_threadsCv.notify_all();
}

namespace {

struct ThreadStart {
    Vm* vm;
    VmThread* thread;
};

unsigned __stdcall ThreadMain(void* arg) {
    auto* start = static_cast<ThreadStart*>(arg);
    Vm& vm = *start->vm;
    VmThread* t = start->thread;
    delete start;
    InitThreadStack(*t);
    CurrentThread = t;
    vm.Lock().lock();
    JMethod* run = vm.Method("java/lang/Thread", "run", "()V");
    JMethod* target = vm.Dispatch(t->javaThread->klass, run);
    vm.Call(*t, target, {Ret(t->javaThread)});
    if (t->exception) {
        Object* e = t->exception;
        t->exception = nullptr;
        vm.Call(*t, vm.Method("java/lang/Thread", "dispatchUncaughtException", "(Ljava/lang/Throwable;)V"),
                {Ret(t->javaThread), Ret(e)});
        t->exception = nullptr;
    }
    vm.Call(*t, vm.Method("java/lang/Thread", "exit", "()V"), {Ret(t->javaThread)});
    t->exception = nullptr;
    Object* jt = t->javaThread;
    vm.MonitorEnter(*t, jt);
    jt->At<i64>(vm.FieldOffset(vm.FindField(jt->klass->jc, "eetop"))) = 0;
    vm.SetThreadStatus(jt, ThreadStatus::Terminated);
    vm.Notify(*t, jt, true);
    vm.MonitorExit(*t, jt);
    CurrentThread = nullptr;
    vm.ThreadExited(t);
    vm.Lock().unlock();
    return 0;
}

} // namespace

void Vm::StartThread(VmThread& parent, Object* javaThread) {
    VmThread* t = NewThread();
    t->javaThread = javaThread;
    static JField* daemon = nullptr;
    javaThread->At<i64>(FieldOffset(FindField(javaThread->klass->jc, "eetop"))) = i64(reinterpret_cast<intptr_t>(t));
    SetThreadStatus(javaThread, ThreadStatus::Runnable);
    (void)daemon;
    (void)parent;
    auto* start = new ThreadStart{this, t};
#ifdef _WIN32
    uintptr_t h = _beginthreadex(nullptr, 256u << 20, ThreadMain, start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (h)
        CloseHandle(reinterpret_cast<HANDLE>(h));
#endif
}

void Vm::ForEachRoot(const std::function<void(Object*&)>& f) {
    for (auto& t : m_threads) {
        if (t->javaThread)
            f(t->javaThread);
        if (t->exception)
            f(t->exception);
        if (t->caught)
            f(t->caught);
        for (Object*& o : t->roots)
            if (o)
                f(o);
        for (Object*& o : t->jniLocals)
            if (o)
                f(o);
        m_interp->ForEachFrameRoot(*t, f);
    }
    for (RClass* c : m_classes) {
        if (!c)
            continue;
        if (c->mirror)
            f(c->mirror);
        for (u32 off : c->staticRefOffsets) {
            Object*& o = *reinterpret_cast<Object**>(c->statics + off);
            if (o)
                f(o);
        }
    }
    if (m_pendingRefs)
        f(m_pendingRefs);
    if (m_archive)
        m_archive->ForEachRoot(f);
    for (Object*& s : m_internedStrings)
        f(s);
    for (Object*& s : m_constantStrings)
        if (s)
            f(s);
    if (m_systemLoader)
        f(m_systemLoader);
    m_natives->ForEachRoot(f);
}

void Vm::ForEachNativeHeld(const std::function<void(Object*)>& f) {
    for (auto& t : m_threads)
        for (Object* o : t->jniLocals)
            if (o)
                f(o);
    for (Object* o : m_natives->GlobalRefs())
        if (o)
            f(o);
}

void Vm::ProcessWeak(const std::function<Object*(Object*)>& forward) {
    DeflateMonitors(forward);
    m_natives->ProcessWeak(forward);
}

void Vm::Exit(int code) {
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(code);
}

bool Vm::Boot(VmThread& t) {
    wk.object = Class(m_u.Object());
    wk.string = Class("java/lang/String");
    wk.klass = Class("java/lang/Class");
    wk.thread = Class("java/lang/Thread");
    wk.byteArray = ArrayClass(PrimitiveClass(BasicType::Byte));
    wk.charArray = ArrayClass(PrimitiveClass(BasicType::Char));
    wk.objectArray = ArrayClass(wk.object);
    wk.stringArray = ArrayClass(wk.string);
    if (!wk.object || !wk.string || !wk.klass || !wk.thread)
        return false;
    // Every class created so far gets its mirror now that java.lang.Class is laid out.
    for (RClass* c : std::vector(m_classes))
        if (c)
            Mirror(t, c);
    for (std::string_view name :
         {"java/lang/Object", "java/lang/String", "java/lang/System", "java/lang/Class", "java/lang/ThreadGroup",
          "java/lang/Thread", "java/lang/reflect/Method", "java/lang/OutOfMemoryError",
          "java/lang/NullPointerException", "java/lang/ClassCastException", "java/lang/ArrayStoreException",
          "java/lang/ArithmeticException", "java/lang/StackOverflowError", "java/lang/IllegalMonitorStateException",
          "java/lang/IllegalArgumentException"})
        if (!Initialize(t, Class(name)))
            return false;
    RootScope roots(t);
    RClass* tg = Class("java/lang/ThreadGroup");
    Object* system = roots(New(t, tg));
    Call(t, Method("java/lang/ThreadGroup", "<init>", "()V"), {Ret(system)});
    if (t.exception)
        return false;
    Object* mainGroup = roots(New(t, tg));
    Call(t, Method("java/lang/ThreadGroup", "<init>", "(Ljava/lang/ThreadGroup;Ljava/lang/String;)V"),
         {Ret(mainGroup), Ret(system), Ret(NewStringUtf8(t, "main"))});
    if (t.exception)
        return false;
    Object* thread = New(t, wk.thread);
    t.javaThread = thread;
    thread->At<i64>(FieldOffset(FindField(wk.thread->jc, "eetop"))) = i64(reinterpret_cast<intptr_t>(&t));
    if (JField* holder = FindField(wk.thread->jc, "priority"))
        thread->At<i32>(FieldOffset(holder)) = 5;
    Call(t, Method("java/lang/Thread", "<init>", "(Ljava/lang/ThreadGroup;Ljava/lang/String;)V"),
         {Ret(thread), Ret(mainGroup), Ret(NewStringUtf8(t, "main"))});
    if (t.exception)
        return false;
    SetThreadStatus(thread, ThreadStatus::Runnable);
    // The archive goes in before the library's own code runs, so no class it holds objects of is initializing.
    if (!m_heapBytes.empty() && Initialize(t, Class("java/lang/Boolean")) && Initialize(t, Class("java/lang/Enum")))
        Archive(t);
    Trace("initPhase1");
    BootMark("initPhase1");
    Call(t, Method("java/lang/System", "initPhase1", "()V"), nullptr, 0);
    if (t.exception)
        return false;
    static const bool phase1Only = std::getenv("RIFT_BOOT_PHASE1") != nullptr;
    if (phase1Only) {
        m_booted = true;
        return true;
    }
    Trace("initPhase2");
    BootMark("initPhase2");
    u64 rc = Call(t, Method("java/lang/System", "initPhase2", "(ZZ)I"), {1, 1});
    if (t.exception || rc != 0)
        return false;
    Trace("initPhase3");
    BootMark("initPhase3");
    Call(t, Method("java/lang/System", "initPhase3", "()V"), nullptr, 0);
    if (t.exception)
        return false;
    auto* loader = reinterpret_cast<Object*>(
        Call(t, Method("java/lang/ClassLoader", "getSystemClassLoader", "()Ljava/lang/ClassLoader;"), nullptr, 0));
    if (t.exception)
        return false;
    m_systemLoader = loader;
    m_natives->SystemLoaderReady(t);
    m_booted = true;
    return true;
}

namespace {

void PrintException(Vm& vm, VmThread& t) {
    Object* e = t.exception;
    t.exception = nullptr;
    std::fprintf(stderr, "Exception in thread \"main\" %s\n", std::string(e->klass->Name()).c_str());
    JMethod* print = vm.Method("java/lang/Throwable", "printStackTrace", "()V");
    if (vm.Booted() && print) {
        vm.Call(t, print, {Ret(e)});
        if (!t.exception)
            return;
        t.exception = nullptr;
    }
    JMethod* msg = vm.Method("java/lang/Throwable", "getMessage", "()Ljava/lang/String;");
    if (msg) {
        auto* s = reinterpret_cast<Object*>(vm.Call(t, msg, {Ret(e)}));
        if (!t.exception && s)
            std::fprintf(stderr, "  message: %s\n", vm.StringUtf8(s).c_str());
        t.exception = nullptr;
    }
    vm.Native().PrintBacktrace(t, e);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info) {
    static std::atomic<bool> once{false};
    if (once.exchange(true))
        return EXCEPTION_CONTINUE_SEARCH;
    EXCEPTION_RECORD* r = info->ExceptionRecord;
    HMODULE mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(r->ExceptionAddress), &mod);
    char name[MAX_PATH] = "?";
    if (mod)
        GetModuleFileNameA(mod, name, MAX_PATH);
    std::fprintf(stderr, "rift: fatal exception 0x%08lx at %s+0x%llx", r->ExceptionCode, name,
                 static_cast<unsigned long long>(static_cast<u8*>(r->ExceptionAddress) - reinterpret_cast<u8*>(mod)));
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
        std::fprintf(stderr, " (%s 0x%llx)", r->ExceptionInformation[0] ? "write" : "read",
                     static_cast<unsigned long long>(r->ExceptionInformation[1]));
    std::fprintf(stderr, "\n");
    HANDLE process = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS);
    if (SymInitialize(process, nullptr, TRUE)) {
        CONTEXT ctx = *info->ContextRecord;
        STACKFRAME64 sf{};
        sf.AddrPC = {ctx.Rip, 0, AddrModeFlat};
        sf.AddrFrame = {ctx.Rbp, 0, AddrModeFlat};
        sf.AddrStack = {ctx.Rsp, 0, AddrModeFlat};
        for (int i = 0; i < 24 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, GetCurrentThread(), &sf, &ctx,
                                               nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr);
             ++i) {
            alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
            auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            IMAGEHLP_LINE64 line{sizeof(IMAGEHLP_LINE64)};
            DWORD lineDisp = 0;
            bool hasSym = SymFromAddr(process, sf.AddrPC.Offset, &disp, sym);
            bool hasLine = SymGetLineFromAddr64(process, sf.AddrPC.Offset, &lineDisp, &line);
            std::fprintf(stderr, "  # %s", hasSym ? sym->Name : "?");
            if (hasLine)
                std::fprintf(stderr, " (%s:%lu)", line.FileName, line.LineNumber);
            std::fprintf(stderr, "\n");
        }
    }
    if (VmThread* t = CurrentThread) {
        Vm& vm = *t->vm;
        for (Frame* f = t->top; f; f = f->parent) {
            JMethod* m = f->code->method;
            std::fprintf(stderr, "  at %s.%s%s bci %u\n", std::string(vm.Sym().Str(m->owner->name)).c_str(),
                         std::string(vm.Sym().Str(m->name)).c_str(), std::string(vm.Sym().Str(m->desc)).c_str(),
                         FrameBci(f));
        }
    }
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void WaitForLock(std::atomic<u32>& word, u32 seen) { WaitOnAddress(&word, &seen, sizeof(seen), INFINITE); }
void WakeLockWaiter(std::atomic<u32>& word) { WakeByAddressSingle(&word); }

namespace {

void RunOnLargeStack(const std::function<void()>& body) {
#ifdef _WIN32
    HANDLE h = CreateThread(
        nullptr, 512u << 20,
        [](void* p) -> DWORD {
            (*static_cast<const std::function<void()>*>(p))();
            return 0;
        },
        const_cast<std::function<void()>*>(&body), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    body();
#endif
}

} // namespace

int Vm::RunTask(const std::function<int(VmThread&)>& task) {
    int exitCode = 0;
    RunOnLargeStack([&] {
        m_lock.lock();
        VmThread& t = *NewThread(usize(4) << 20);
        InitThreadStack(t);
        CurrentThread = &t;
        t.state = u32(ThreadState::InVm);
        if (!Boot(t)) {
            std::fprintf(stderr, "rift: VM bootstrap failed\n");
            if (t.exception)
                PrintException(*this, t);
            exitCode = 1;
        } else {
            exitCode = task(t);
        }
        m_lock.unlock();
    });
    std::fflush(stdout);
    return exitCode;
}

void ExitProcessNow(int code) {
    std::fflush(stdout);
    std::fflush(stderr);
    BootMark("exit");
    SamplerReport();
    // Diagnostics that report at exit need the normal path.
    if (std::getenv("RIFT_INTERP_PROFILE") || std::getenv("RIFT_MEM_REPORT"))
        std::exit(code);
    std::_Exit(code);
}

void InstallCrashFilter() {
    SetUnhandledExceptionFilter(CrashFilter);
}

int Vm::Run(JClass* mainClass, const std::vector<std::string>& args) {
    m_args = args;
    InstallCrashFilter();
    int exitCode = 0;
    auto body = [&] {
        StartSampler();
        m_lock.lock();
        VmThread& t = *NewThread(usize(4) << 20);
        InitThreadStack(t);
        CurrentThread = &t;
        t.state = u32(ThreadState::InVm);
        // The hook registers compiled code before the class library boots, so booting runs it too.
        if (m_bootHook && !m_bootHook(t)) {
            if (t.exception)
                PrintException(*this, t);
            exitCode = 1;
            m_lock.unlock();
            return;
        }
        if (!Boot(t)) {
            std::fprintf(stderr, "rift: VM bootstrap failed\n");
            if (t.exception)
                PrintException(*this, t);
            exitCode = 1;
            m_lock.unlock();
            return;
        }
        BootMark("class library booted");
        if (DumpingHeap()) {
            std::vector<u8> bytes;
            std::string why;
            bool ok = HeapArchive::Dump(*this, t, bytes, why);
            if (ok) {
                std::FILE* f = std::fopen(m_dumpHeap.c_str(), "wb");
                ok = f && std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
                if (f)
                    std::fclose(f);
                if (!ok)
                    why = "cannot write " + m_dumpHeap;
            }
            if (!ok)
                std::fprintf(stderr, "rift: heap archive: %s\n", why.c_str());
            exitCode = ok ? 0 : 1;
            m_lock.unlock();
            return;
        }
        RClass* mc = Class(mainClass);
        JMethod* main = mainClass->DeclaredMethod(Sym().Intern("main"), Sym().Intern("([Ljava/lang/String;)V"));
        if (!main || !Initialize(t, mc)) {
            if (t.exception)
                PrintException(*this, t);
            else
                std::fprintf(stderr, "rift: no main method\n");
            exitCode = 1;
            m_lock.unlock();
            return;
        }
        RootScope roots(t);
        Array* argv = static_cast<Array*>(roots(NewArray(t, wk.stringArray, i32(args.size()))));
        for (usize i = 0; i < args.size(); ++i)
            argv->Elements<Object*>()[i] = NewStringUtf8(t, args[i]);
        BootMark("main");
        Call(t, main, {Ret(argv)});
        BootMark("main returned");
        if (t.exception) {
            PrintException(*this, t);
            exitCode = 1;
        }
        // DestroyJavaVM: wait for non-daemon threads, then run shutdown hooks.
        while (true) {
            bool waiting = false;
            for (auto& other : m_threads)
                if (other.get() != &t && other->javaThread && !m_natives->IsDaemon(*this, other->javaThread))
                    waiting = true;
            if (!waiting)
                break;
            m_threadsCv.wait(m_lock);
        }
        Call(t, Method("java/lang/Shutdown", "shutdown", "()V"), nullptr, 0);
        t.exception = nullptr;
        m_lock.unlock();
    };
#ifdef _WIN32
    struct Ctx {
        decltype(body)* f;
    } ctx{&body};
    HANDLE h = CreateThread(
        nullptr, 512u << 20,
        [](void* p) -> DWORD {
            (*static_cast<Ctx*>(p)->f)();
            return 0;
        },
        &ctx, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    body();
#endif
    std::fflush(stdout);
    return exitCode;
}

} // namespace Rift::Runtime
