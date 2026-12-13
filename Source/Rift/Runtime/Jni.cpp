#include "Rift/Lib/Natives/Support.h"

#include <jni.h>

#include <cstdarg>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Rift::Runtime {

namespace {

// JNIEnv is a per-thread struct whose first member is the function table.
struct EnvImpl {
    const JNINativeInterface_* functions;
    VmThread* thread;
};

Vm* g_vm = nullptr;
JNINativeInterface_ g_table{};
JNIInvokeInterface_ g_invoke{};
JavaVM_ g_javaVm{&g_invoke};
std::unordered_map<u32, void*> g_bound;      // method id -> resolved native entry
std::unordered_map<u32, void*> g_registered; // RegisterNatives
std::vector<Object**> g_weak;

VmThread& T(JNIEnv* e) { return *reinterpret_cast<EnvImpl*>(e)->thread; }

// Natives run with the VM lock released; every JNI function takes it back for its duration.
struct Scope {
    VmThread& t;
    Vm& vm;
    bool relock;
    explicit Scope(JNIEnv* e) : t(T(e)), vm(*t.vm), relock(t.inNative) {
        if (relock) {
            vm.Lock().lock();
            t.inNative = false;
        }
    }
    ~Scope() {
        if (relock) {
            t.inNative = true;
            vm.Lock().unlock();
        }
    }
};

// Weak globals are tagged slot pointers; every other reference is the object pointer itself. The collector never
// moves an object a local or global reference holds, so native code may keep these pointers.
Object* D(jobject j) {
    auto v = reinterpret_cast<uintptr_t>(j);
    return v & 1 ? *reinterpret_cast<Object**>(v - 1) : reinterpret_cast<Object*>(j);
}

template <typename J = jobject> J L(VmThread& t, Object* o) {
    if (o)
        t.jniLocals.push_back(o);
    return reinterpret_cast<J>(o);
}

RClass* C(Vm& vm, jclass c) { return vm.FromMirror(D(c)); }

JMethod* M(jmethodID m) { return reinterpret_cast<JMethod*>(m); }
JField* F(jfieldID f) { return reinterpret_cast<JField*>(f); }

// Modified UTF-8, as JNI defines it.
std::string ToModifiedUtf8(std::u16string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char16_t c : s) {
        if (c != 0 && c < 0x80) {
            out.push_back(char(c));
        } else if (c < 0x800) {
            out.push_back(char(0xc0 | (c >> 6)));
            out.push_back(char(0x80 | (c & 0x3f)));
        } else {
            out.push_back(char(0xe0 | (c >> 12)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3f)));
            out.push_back(char(0x80 | (c & 0x3f)));
        }
    }
    return out;
}

std::u16string FromModifiedUtf8(const char* s) {
    std::u16string out;
    auto* p = reinterpret_cast<const u8*>(s);
    while (*p) {
        u8 b = *p++;
        if (b < 0x80) {
            out.push_back(b);
        } else if ((b & 0xe0) == 0xc0 && *p) {
            out.push_back(char16_t(((b & 0x1f) << 6) | (*p++ & 0x3f)));
        } else if ((b & 0xf0) == 0xe0 && p[0] && p[1]) {
            out.push_back(char16_t(((b & 0x0f) << 12) | ((p[0] & 0x3f) << 6) | (p[1] & 0x3f)));
            p += 2;
        } else if ((b & 0xf8) == 0xf0 && p[0] && p[1] && p[2]) {
            u32 cp = ((b & 7) << 18) | ((p[0] & 0x3f) << 12) | ((p[1] & 0x3f) << 6) | (p[2] & 0x3f);
            p += 3;
            cp -= 0x10000;
            out.push_back(char16_t(0xd800 | (cp >> 10)));
            out.push_back(char16_t(0xdc00 | (cp & 0x3ff)));
        } else {
            out.push_back(0xfffd);
        }
    }
    return out;
}

std::string Mangle(std::string_view s) {
    std::string out;
    std::u16string w = Utf8ToUtf16(s);
    for (char16_t c : w) {
        if (c == '/')
            out += '_';
        else if (c == '_')
            out += "_1";
        else if (c == ';')
            out += "_2";
        else if (c == '[')
            out += "_3";
        else if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
            out += char(c);
        else
            out += std::format("_0{:04x}", u32(c));
    }
    return out;
}

// Parameter kinds of a method descriptor: one of ZBCSIJFDL per parameter.
std::string ParamKinds(std::string_view desc) {
    std::string kinds;
    usize i = 1;
    while (i < desc.size() && desc[i] != ')') {
        char c = desc[i];
        if (c == '[') {
            while (desc[i] == '[')
                ++i;
            if (desc[i] == 'L')
                i = desc.find(';', i);
            ++i;
            kinds += 'L';
        } else if (c == 'L') {
            i = desc.find(';', i) + 1;
            kinds += 'L';
        } else {
            kinds += c;
            ++i;
        }
    }
    return kinds;
}

u64 Canonical(char k, u64 raw) {
    switch (k) {
    case 'Z':
        return (raw & 0xff) != 0;
    case 'B':
        return u64(i64(i8(raw)));
    case 'C':
        return u16(raw);
    case 'S':
        return u64(i64(i16(raw)));
    case 'I':
        return u64(i64(i32(raw)));
    case 'F':
        return u32(raw);
    default:
        return raw;
    }
}

// Argument sources of the Call*Method families: C varargs or a jvalue array.
struct Args {
    va_list* ap = nullptr;
    const jvalue* jv = nullptr;
    u64 Next(char k, usize i) {
        if (jv) {
            const jvalue& v = jv[i];
            switch (k) {
            case 'Z':
                return v.z != 0;
            case 'B':
                return u64(i64(v.b));
            case 'C':
                return v.c;
            case 'S':
                return u64(i64(v.s));
            case 'I':
                return u64(i64(v.i));
            case 'J':
                return u64(v.j);
            case 'F':
                return std::bit_cast<u32>(v.f);
            case 'D':
                return std::bit_cast<u64>(v.d);
            default:
                return reinterpret_cast<u64>(D(v.l));
            }
        }
        switch (k) {
        case 'Z':
        case 'B':
        case 'C':
        case 'S':
        case 'I':
            return Canonical(k, u64(i64(va_arg(*ap, jint))));
        case 'J':
            return u64(va_arg(*ap, jlong));
        case 'F':
            return std::bit_cast<u32>(float(va_arg(*ap, jdouble)));
        case 'D':
            return std::bit_cast<u64>(va_arg(*ap, jdouble));
        default:
            return reinterpret_cast<u64>(D(va_arg(*ap, jobject)));
        }
    }
};

enum class Mode { Virtual, Nonvirtual, Static };

u64 Invoke(VmThread& t, jobject self, jclass cls, jmethodID mid, Mode mode, Args args) {
    Vm& vm = *t.vm;
    JMethod* m = M(mid);
    std::string kinds = ParamKinds(vm.Sym().Str(m->desc));
    std::vector<u64> av;
    av.reserve(kinds.size() + 1);
    Object* recv = mode == Mode::Static ? nullptr : D(self);
    if (mode != Mode::Static) {
        if (!recv) {
            vm.Throw(t, "java/lang/NullPointerException");
            return 0;
        }
        av.push_back(reinterpret_cast<u64>(recv));
    } else if (!vm.Initialize(t, vm.Class(m->owner))) {
        return 0;
    }
    for (usize i = 0; i < kinds.size(); ++i)
        av.push_back(args.Next(kinds[i], i));
    JMethod* target = m;
    if (mode == Mode::Virtual && !(m->access & AccPrivate) && m->name != vm.Sym().Intern("<init>"))
        target = vm.Dispatch(recv->klass, m);
    else if (mode == Mode::Nonvirtual && cls)
        if (RClass* c = C(vm, cls); c && c->jc)
            if (JMethod* r = vm.FindMethod(c->jc, vm.Sym().Str(m->name), vm.Sym().Str(m->desc)))
                target = r;
    if (!target) {
        vm.Throw(t, "java/lang/AbstractMethodError", std::string(vm.Sym().Str(m->name)));
        return 0;
    }
    return vm.Call(t, target, av.data(), u32(av.size()));
}

// Java code reached through JNI may only throw; a pending exception makes the result meaningless.
template <typename R> R Result(VmThread& t, u64 r) {
    if constexpr (std::is_same_v<R, void>) {
        (void)t;
        (void)r;
    } else if constexpr (std::is_same_v<R, jobject>) {
        return t.exception ? nullptr : L(t, reinterpret_cast<Object*>(r));
    } else if constexpr (std::is_same_v<R, jboolean>) {
        return jboolean(r & 1);
    } else if constexpr (std::is_same_v<R, jfloat>) {
        return std::bit_cast<float>(u32(r));
    } else if constexpr (std::is_same_v<R, jdouble>) {
        return std::bit_cast<double>(r);
    } else {
        return R(r);
    }
}

#define JNI_CALLS(Name, R)                                                                                          \
    R JNICALL Call##Name##Method(JNIEnv* e, jobject o, jmethodID m, ...) {                                          \
        Scope s(e);                                                                                                 \
        va_list ap;                                                                                                 \
        va_start(ap, m);                                                                                            \
        u64 r = Invoke(s.t, o, nullptr, m, Mode::Virtual, {&ap, nullptr});                                         \
        va_end(ap);                                                                                                 \
        return Result<R>(s.t, r);                                                                                   \
    }                                                                                                               \
    R JNICALL Call##Name##MethodV(JNIEnv* e, jobject o, jmethodID m, va_list ap) {                                  \
        Scope s(e);                                                                                                 \
        va_list copy;                                                                                               \
        va_copy(copy, ap);                                                                                          \
        u64 r = Invoke(s.t, o, nullptr, m, Mode::Virtual, {&copy, nullptr});                                        \
        va_end(copy);                                                                                               \
        return Result<R>(s.t, r);                                                                                   \
    }                                                                                                               \
    R JNICALL Call##Name##MethodA(JNIEnv* e, jobject o, jmethodID m, const jvalue* a) {                             \
        Scope s(e);                                                                                                 \
        return Result<R>(s.t, Invoke(s.t, o, nullptr, m, Mode::Virtual, {nullptr, a}));                            \
    }                                                                                                               \
    R JNICALL CallNonvirtual##Name##Method(JNIEnv* e, jobject o, jclass c, jmethodID m, ...) {                      \
        Scope s(e);                                                                                                 \
        va_list ap;                                                                                                 \
        va_start(ap, m);                                                                                            \
        u64 r = Invoke(s.t, o, c, m, Mode::Nonvirtual, {&ap, nullptr});                                             \
        va_end(ap);                                                                                                 \
        return Result<R>(s.t, r);                                                                                   \
    }                                                                                                               \
    R JNICALL CallNonvirtual##Name##MethodV(JNIEnv* e, jobject o, jclass c, jmethodID m, va_list ap) {              \
        Scope s(e);                                                                                                 \
        va_list copy;                                                                                               \
        va_copy(copy, ap);                                                                                          \
        u64 r = Invoke(s.t, o, c, m, Mode::Nonvirtual, {&copy, nullptr});                                           \
        va_end(copy);                                                                                               \
        return Result<R>(s.t, r);                                                                                   \
    }                                                                                                               \
    R JNICALL CallNonvirtual##Name##MethodA(JNIEnv* e, jobject o, jclass c, jmethodID m, const jvalue* a) {         \
        Scope s(e);                                                                                                 \
        return Result<R>(s.t, Invoke(s.t, o, c, m, Mode::Nonvirtual, {nullptr, a}));                                \
    }                                                                                                               \
    R JNICALL CallStatic##Name##Method(JNIEnv* e, jclass c, jmethodID m, ...) {                                     \
        Scope s(e);                                                                                                 \
        va_list ap;                                                                                                 \
        va_start(ap, m);                                                                                            \
        u64 r = Invoke(s.t, nullptr, c, m, Mode::Static, {&ap, nullptr});                                           \
        va_end(ap);                                                                                                 \
        return Result<R>(s.t, r);                                                                                   \
    }                                                                                                               \
    R JNICALL CallStatic##Name##MethodV(JNIEnv* e, jclass c, jmethodID m, va_list ap) {                             \
        Scope s(e);                                                                                                 \
        va_list copy;                                                                                               \
        va_copy(copy, ap);                                                                                          \
        u64 r = Invoke(s.t, nullptr, c, m, Mode::Static, {&copy, nullptr});                                         \
        va_end(copy);                                                                                               \
        return Result<R>(s.t, r);                                                                                   \
    }                                                                                                               \
    R JNICALL CallStatic##Name##MethodA(JNIEnv* e, jclass c, jmethodID m, const jvalue* a) {                        \
        Scope s(e);                                                                                                 \
        return Result<R>(s.t, Invoke(s.t, nullptr, c, m, Mode::Static, {nullptr, a}));                             \
    }

JNI_CALLS(Object, jobject)
JNI_CALLS(Boolean, jboolean)
JNI_CALLS(Byte, jbyte)
JNI_CALLS(Char, jchar)
JNI_CALLS(Short, jshort)
JNI_CALLS(Int, jint)
JNI_CALLS(Long, jlong)
JNI_CALLS(Float, jfloat)
JNI_CALLS(Double, jdouble)
JNI_CALLS(Void, void)

// Fields

template <typename R> R LoadAs(const u8* p) {
    if constexpr (std::is_same_v<R, jobject>)
        return *reinterpret_cast<Object* const*>(p) ? reinterpret_cast<jobject>(*reinterpret_cast<Object* const*>(p))
                                                    : nullptr;
    else
        return *reinterpret_cast<const R*>(p);
}

template <typename R> void StoreAs(u8* p, R v) {
    if constexpr (std::is_same_v<R, jobject>)
        *reinterpret_cast<Object**>(p) = D(v);
    else
        *reinterpret_cast<R*>(p) = v;
}

template <typename R> R Out(VmThread& t, R v) {
    if constexpr (std::is_same_v<R, jobject>)
        return L(t, D(v));
    else
        return v;
}

u8* FieldAddress(Vm& vm, jobject o, jfieldID f) { return reinterpret_cast<u8*>(D(o)) + vm.FieldOffset(F(f)); }

#define JNI_FIELDS(Name, R)                                                                                         \
    R JNICALL Get##Name##Field(JNIEnv* e, jobject o, jfieldID f) {                                                  \
        Scope s(e);                                                                                                 \
        R v = LoadAs<R>(FieldAddress(s.vm, o, f));                                                                  \
        return Out<R>(s.t, v);                                                                                      \
    }                                                                                                               \
    void JNICALL Set##Name##Field(JNIEnv* e, jobject o, jfieldID f, R v) {                                          \
        Scope s(e);                                                                                                 \
        StoreAs<R>(FieldAddress(s.vm, o, f), v);                                                                    \
    }                                                                                                               \
    R JNICALL GetStatic##Name##Field(JNIEnv* e, jclass, jfieldID f) {                                               \
        Scope s(e);                                                                                                 \
        R v = LoadAs<R>(s.vm.StaticAddress(F(f)));                                                                  \
        return Out<R>(s.t, v);                                                                                      \
    }                                                                                                               \
    void JNICALL SetStatic##Name##Field(JNIEnv* e, jclass, jfieldID f, R v) {                                       \
        Scope s(e);                                                                                                 \
        StoreAs<R>(s.vm.StaticAddress(F(f)), v);                                                                    \
    }

JNI_FIELDS(Object, jobject)
JNI_FIELDS(Boolean, jboolean)
JNI_FIELDS(Byte, jbyte)
JNI_FIELDS(Char, jchar)
JNI_FIELDS(Short, jshort)
JNI_FIELDS(Int, jint)
JNI_FIELDS(Long, jlong)
JNI_FIELDS(Float, jfloat)
JNI_FIELDS(Double, jdouble)

// Primitive arrays: the heap never moves, so elements are handed out in place.

template <BasicType B> RClass* PrimArray(Vm& vm) { return vm.ArrayClass(vm.PrimitiveClass(B)); }

bool CheckRange(VmThread& t, Array* a, jsize start, jsize len) {
    if (start < 0 || len < 0 || i64(start) + len > a->length) {
        t.vm->Throw(t, "java/lang/ArrayIndexOutOfBoundsException",
                    std::format("Array region {}..{} out of bounds for length {}", start, i64(start) + len, a->length));
        return false;
    }
    return true;
}

// Native code may keep an element pointer past the call that handed it out, so the array stays put until released.
void* PinElements(JNIEnv* e, jobject a) {
    Scope s(e);
    auto* arr = static_cast<Array*>(D(a));
    s.vm.GetHeap().Pin(arr);
    return arr->Data();
}

void UnpinElements(JNIEnv* e, jobject a) {
    Scope s(e);
    s.vm.GetHeap().Unpin(D(a));
}

#define JNI_ARRAYS(Name, R, B)                                                                                      \
    R##Array JNICALL New##Name##Array(JNIEnv* e, jsize n) {                                                         \
        Scope s(e);                                                                                                 \
        return L<R##Array>(s.t, s.vm.NewArray(s.t, PrimArray<B>(s.vm), n));                                         \
    }                                                                                                               \
    R* JNICALL Get##Name##ArrayElements(JNIEnv* e, R##Array a, jboolean* isCopy) {                                  \
        if (isCopy)                                                                                                 \
            *isCopy = JNI_FALSE;                                                                                    \
        return static_cast<R*>(PinElements(e, a));                                                                  \
    }                                                                                                               \
    void JNICALL Release##Name##ArrayElements(JNIEnv* e, R##Array a, R*, jint mode) {                               \
        if (mode != JNI_COMMIT)                                                                                     \
            UnpinElements(e, a);                                                                                    \
    }                                                                                                               \
    void JNICALL Get##Name##ArrayRegion(JNIEnv* e, R##Array a, jsize start, jsize len, R* buf) {                    \
        auto* arr = static_cast<Array*>(D(a));                                                                      \
        if (start < 0 || len < 0 || i64(start) + len > arr->length) {                                              \
            Scope s(e);                                                                                             \
            CheckRange(s.t, arr, start, len);                                                                       \
            return;                                                                                                 \
        }                                                                                                           \
        std::memcpy(buf, arr->Elements<R>() + start, usize(len) * sizeof(R));                                       \
    }                                                                                                               \
    void JNICALL Set##Name##ArrayRegion(JNIEnv* e, R##Array a, jsize start, jsize len, const R* buf) {              \
        auto* arr = static_cast<Array*>(D(a));                                                                      \
        if (start < 0 || len < 0 || i64(start) + len > arr->length) {                                              \
            Scope s(e);                                                                                             \
            CheckRange(s.t, arr, start, len);                                                                       \
            return;                                                                                                 \
        }                                                                                                           \
        std::memcpy(arr->Elements<R>() + start, buf, usize(len) * sizeof(R));                                       \
    }

JNI_ARRAYS(Boolean, jboolean, BasicType::Boolean)
JNI_ARRAYS(Byte, jbyte, BasicType::Byte)
JNI_ARRAYS(Char, jchar, BasicType::Char)
JNI_ARRAYS(Short, jshort, BasicType::Short)
JNI_ARRAYS(Int, jint, BasicType::Int)
JNI_ARRAYS(Long, jlong, BasicType::Long)
JNI_ARRAYS(Float, jfloat, BasicType::Float)
JNI_ARRAYS(Double, jdouble, BasicType::Double)

// Classes and objects

RClass* ClassByName(Vm& vm, std::string_view n) {
    if (n.empty())
        return nullptr;
    if (n[0] != '[')
        return vm.Class(n);
    std::string_view e = n.substr(1);
    RClass* comp = nullptr;
    switch (e[0]) {
    case 'Z':
        comp = vm.PrimitiveClass(BasicType::Boolean);
        break;
    case 'B':
        comp = vm.PrimitiveClass(BasicType::Byte);
        break;
    case 'C':
        comp = vm.PrimitiveClass(BasicType::Char);
        break;
    case 'S':
        comp = vm.PrimitiveClass(BasicType::Short);
        break;
    case 'I':
        comp = vm.PrimitiveClass(BasicType::Int);
        break;
    case 'J':
        comp = vm.PrimitiveClass(BasicType::Long);
        break;
    case 'F':
        comp = vm.PrimitiveClass(BasicType::Float);
        break;
    case 'D':
        comp = vm.PrimitiveClass(BasicType::Double);
        break;
    case 'L':
        comp = vm.Class(e.substr(1, e.size() - 2));
        break;
    case '[':
        comp = ClassByName(vm, e);
        break;
    default:
        break;
    }
    return comp ? vm.ArrayClass(comp) : nullptr;
}

jint JNICALL GetVersion(JNIEnv*) { return JNI_VERSION_21; }

jclass JNICALL DefineClass(JNIEnv* e, const char*, jobject, const jbyte*, jsize) {
    Scope s(e);
    s.vm.Throw(s.t, "java/lang/UnsupportedOperationException", "JNI DefineClass in a closed world");
    return nullptr;
}

jclass JNICALL FindClass(JNIEnv* e, const char* name) {
    Scope s(e);
    std::string n(name);
    std::replace(n.begin(), n.end(), '.', '/');
    RClass* c = ClassByName(s.vm, n);
    if (!c) {
        s.vm.Throw(s.t, "java/lang/NoClassDefFoundError", n);
        return nullptr;
    }
    if (!s.vm.Initialize(s.t, c))
        return nullptr;
    return L<jclass>(s.t, s.vm.Mirror(s.t, c));
}

jmethodID JNICALL FromReflectedMethod(JNIEnv* e, jobject method) {
    Scope s(e);
    Object* o = D(method);
    std::string_view cls = o->klass->Name();
    RClass* owner = s.vm.FromMirror(o->At<Object*>(Off(s.t, cls, "clazz")));
    i32 slot = o->At<i32>(Off(s.t, cls, "slot"));
    return reinterpret_cast<jmethodID>(&owner->jc->methods[usize(slot)]);
}

jfieldID JNICALL FromReflectedField(JNIEnv* e, jobject field) {
    Scope s(e);
    Object* o = D(field);
    RClass* owner = s.vm.FromMirror(o->At<Object*>(Off(s.t, "java/lang/reflect/Field", "clazz")));
    i32 slot = o->At<i32>(Off(s.t, "java/lang/reflect/Field", "slot"));
    return reinterpret_cast<jfieldID>(&owner->jc->fields[usize(slot)]);
}

jobject JNICALL ToReflectedMethod(JNIEnv*, jclass, jmethodID, jboolean) { return nullptr; }
jobject JNICALL ToReflectedField(JNIEnv*, jclass, jfieldID, jboolean) { return nullptr; }

jclass JNICALL GetSuperclass(JNIEnv* e, jclass c) {
    Scope s(e);
    RClass* rc = C(s.vm, c);
    if (!rc || (rc->jc && rc->jc->IsInterface()) || !rc->super)
        return nullptr;
    return L<jclass>(s.t, s.vm.Mirror(s.t, rc->super));
}

jboolean JNICALL IsAssignableFrom(JNIEnv* e, jclass a, jclass b) {
    Scope s(e);
    return s.vm.IsAssignable(C(s.vm, a), C(s.vm, b));
}

jint JNICALL Throw(JNIEnv* e, jthrowable obj) {
    Scope s(e);
    s.t.exception = D(obj);
    return 0;
}

jint JNICALL ThrowNew(JNIEnv* e, jclass c, const char* msg) {
    Scope s(e);
    RClass* rc = C(s.vm, c);
    s.vm.Throw(s.t, rc->Name(), msg ? std::string_view(msg) : std::string_view{});
    return 0;
}

jthrowable JNICALL ExceptionOccurred(JNIEnv* e) {
    VmThread& t = T(e);
    return t.exception ? L<jthrowable>(t, t.exception) : nullptr;
}

void JNICALL ExceptionDescribe(JNIEnv* e) {
    Scope s(e);
    Object* ex = s.t.exception;
    if (!ex)
        return;
    s.t.exception = nullptr;
    std::fprintf(stderr, "Exception in native code: %s\n", std::string(ex->klass->Name()).c_str());
    s.vm.Native().PrintBacktrace(s.t, ex);
}

void JNICALL ExceptionClear(JNIEnv* e) { T(e).exception = nullptr; }
jboolean JNICALL ExceptionCheck(JNIEnv* e) { return T(e).exception != nullptr; }

void JNICALL FatalError(JNIEnv*, const char* msg) {
    std::fprintf(stderr, "rift: JNI FatalError: %s\n", msg ? msg : "");
    std::fflush(stderr);
    std::abort();
}

jint JNICALL PushLocalFrame(JNIEnv* e, jint) {
    VmThread& t = T(e);
    t.jniFrames.push_back(t.jniLocals.size());
    return 0;
}

jobject JNICALL PopLocalFrame(JNIEnv* e, jobject result) {
    VmThread& t = T(e);
    Object* r = D(result);
    if (!t.jniFrames.empty()) {
        t.jniLocals.resize(t.jniFrames.back());
        t.jniFrames.pop_back();
    }
    return L(t, r);
}

jobject JNICALL NewGlobalRef(JNIEnv* e, jobject o) {
    Scope s(e);
    Object* obj = D(o);
    if (!obj)
        return nullptr;
    s.vm.Native().GlobalRefs().push_back(obj);
    return reinterpret_cast<jobject>(obj);
}

void JNICALL DeleteGlobalRef(JNIEnv* e, jobject o) {
    Scope s(e);
    auto& refs = s.vm.Native().GlobalRefs();
    auto it = std::find(refs.rbegin(), refs.rend(), D(o));
    if (it != refs.rend()) {
        *it = refs.back();
        refs.pop_back();
    }
}

void JNICALL DeleteLocalRef(JNIEnv*, jobject) {}

jboolean JNICALL IsSameObject(JNIEnv*, jobject a, jobject b) { return D(a) == D(b); }

jobject JNICALL NewLocalRef(JNIEnv* e, jobject o) { return L(T(e), D(o)); }
jint JNICALL EnsureLocalCapacity(JNIEnv*, jint) { return 0; }

jobject JNICALL AllocObject(JNIEnv* e, jclass c) {
    Scope s(e);
    RClass* rc = C(s.vm, c);
    if (!s.vm.Initialize(s.t, rc))
        return nullptr;
    return L(s.t, s.vm.New(s.t, rc));
}

jobject NewObjectWith(JNIEnv* e, jclass c, jmethodID m, Args args) {
    Scope s(e);
    RClass* rc = C(s.vm, c);
    if (!s.vm.Initialize(s.t, rc))
        return nullptr;
    RootScope roots(s.t);
    Object* o = roots(s.vm.New(s.t, rc));
    if (!o)
        return nullptr;
    Invoke(s.t, reinterpret_cast<jobject>(o), nullptr, m, Mode::Nonvirtual, args);
    return s.t.exception ? nullptr : L(s.t, o);
}

jobject JNICALL NewObject(JNIEnv* e, jclass c, jmethodID m, ...) {
    va_list ap;
    va_start(ap, m);
    jobject r = NewObjectWith(e, c, m, {&ap, nullptr});
    va_end(ap);
    return r;
}

jobject JNICALL NewObjectV(JNIEnv* e, jclass c, jmethodID m, va_list ap) {
    va_list copy;
    va_copy(copy, ap);
    jobject r = NewObjectWith(e, c, m, {&copy, nullptr});
    va_end(copy);
    return r;
}

jobject JNICALL NewObjectA(JNIEnv* e, jclass c, jmethodID m, const jvalue* a) {
    return NewObjectWith(e, c, m, {nullptr, a});
}

jclass JNICALL GetObjectClass(JNIEnv* e, jobject o) {
    Scope s(e);
    return L<jclass>(s.t, s.vm.Mirror(s.t, D(o)->klass));
}

jboolean JNICALL IsInstanceOf(JNIEnv* e, jobject o, jclass c) {
    Scope s(e);
    Object* obj = D(o);
    return !obj || s.vm.IsInstance(obj, C(s.vm, c));
}

jmethodID FindMethodId(JNIEnv* e, jclass c, const char* name, const char* sig, bool isStatic) {
    Scope s(e);
    RClass* rc = C(s.vm, c);
    if (isStatic && !s.vm.Initialize(s.t, rc))
        return nullptr;
    JMethod* m = rc && rc->jc ? s.vm.FindMethod(rc->jc, name, sig) : nullptr;
    if (!m && rc && rc->isArray)
        m = s.vm.FindMethod(s.vm.wk.object->jc, name, sig);
    if (!m || bool(m->access & AccStatic) != isStatic) {
        s.vm.Throw(s.t, "java/lang/NoSuchMethodError", std::format("{}.{}{}", rc ? rc->Name() : "?", name, sig));
        return nullptr;
    }
    return reinterpret_cast<jmethodID>(m);
}

jmethodID JNICALL GetMethodID(JNIEnv* e, jclass c, const char* n, const char* sig) {
    return FindMethodId(e, c, n, sig, false);
}
jmethodID JNICALL GetStaticMethodID(JNIEnv* e, jclass c, const char* n, const char* sig) {
    return FindMethodId(e, c, n, sig, true);
}

jfieldID FindFieldId(JNIEnv* e, jclass c, const char* name, const char* sig, bool isStatic) {
    Scope s(e);
    RClass* rc = C(s.vm, c);
    if (!s.vm.Initialize(s.t, rc))
        return nullptr;
    JField* f = rc && rc->jc ? s.vm.FindField(rc->jc, name, sig) : nullptr;
    if (!f || f->IsStatic() != isStatic) {
        s.vm.Throw(s.t, "java/lang/NoSuchFieldError", name);
        return nullptr;
    }
    return reinterpret_cast<jfieldID>(f);
}

jfieldID JNICALL GetFieldID(JNIEnv* e, jclass c, const char* n, const char* sig) {
    return FindFieldId(e, c, n, sig, false);
}
jfieldID JNICALL GetStaticFieldID(JNIEnv* e, jclass c, const char* n, const char* sig) {
    return FindFieldId(e, c, n, sig, true);
}

// Strings

jstring JNICALL NewString(JNIEnv* e, const jchar* chars, jsize len) {
    Scope s(e);
    return L<jstring>(s.t, s.vm.NewString(s.t, std::u16string_view(reinterpret_cast<const char16_t*>(chars), len)));
}

jsize JNICALL GetStringLength(JNIEnv* e, jstring str) {
    Scope s(e);
    return jsize(s.vm.StringChars(D(str)).size());
}

const jchar* JNICALL GetStringChars(JNIEnv* e, jstring str, jboolean* isCopy) {
    Scope s(e);
    std::u16string chars = s.vm.StringChars(D(str));
    auto* out = static_cast<jchar*>(std::malloc((chars.size() + 1) * sizeof(jchar)));
    std::memcpy(out, chars.data(), chars.size() * sizeof(jchar));
    out[chars.size()] = 0;
    if (isCopy)
        *isCopy = JNI_TRUE;
    return out;
}

void JNICALL ReleaseStringChars(JNIEnv*, jstring, const jchar* chars) { std::free(const_cast<jchar*>(chars)); }

jstring JNICALL NewStringUTF(JNIEnv* e, const char* utf) {
    if (!utf)
        return nullptr;
    Scope s(e);
    return L<jstring>(s.t, s.vm.NewString(s.t, FromModifiedUtf8(utf)));
}

jsize JNICALL GetStringUTFLength(JNIEnv* e, jstring str) {
    Scope s(e);
    return jsize(ToModifiedUtf8(s.vm.StringChars(D(str))).size());
}

jlong JNICALL GetStringUTFLengthAsLong(JNIEnv* e, jstring str) {
    Scope s(e);
    return jlong(ToModifiedUtf8(s.vm.StringChars(D(str))).size());
}

const char* JNICALL GetStringUTFChars(JNIEnv* e, jstring str, jboolean* isCopy) {
    Scope s(e);
    std::string utf = ToModifiedUtf8(s.vm.StringChars(D(str)));
    auto* out = static_cast<char*>(std::malloc(utf.size() + 1));
    std::memcpy(out, utf.c_str(), utf.size() + 1);
    if (isCopy)
        *isCopy = JNI_TRUE;
    return out;
}

void JNICALL ReleaseStringUTFChars(JNIEnv*, jstring, const char* chars) { std::free(const_cast<char*>(chars)); }

void JNICALL GetStringRegion(JNIEnv* e, jstring str, jsize start, jsize len, jchar* buf) {
    Scope s(e);
    std::u16string chars = s.vm.StringChars(D(str));
    if (start < 0 || len < 0 || usize(start) + usize(len) > chars.size()) {
        s.vm.Throw(s.t, "java/lang/StringIndexOutOfBoundsException");
        return;
    }
    std::memcpy(buf, chars.data() + start, usize(len) * sizeof(jchar));
}

void JNICALL GetStringUTFRegion(JNIEnv* e, jstring str, jsize start, jsize len, char* buf) {
    Scope s(e);
    std::u16string chars = s.vm.StringChars(D(str));
    if (start < 0 || len < 0 || usize(start) + usize(len) > chars.size()) {
        s.vm.Throw(s.t, "java/lang/StringIndexOutOfBoundsException");
        return;
    }
    std::string utf = ToModifiedUtf8(std::u16string_view(chars).substr(usize(start), usize(len)));
    std::memcpy(buf, utf.c_str(), utf.size() + 1);
}

const jchar* JNICALL GetStringCritical(JNIEnv* e, jstring s, jboolean* isCopy) { return GetStringChars(e, s, isCopy); }
void JNICALL ReleaseStringCritical(JNIEnv* e, jstring s, const jchar* c) { ReleaseStringChars(e, s, c); }

// Arrays

jsize JNICALL GetArrayLength(JNIEnv*, jarray a) { return static_cast<Array*>(D(a))->length; }

jobjectArray JNICALL NewObjectArray(JNIEnv* e, jsize n, jclass elem, jobject init) {
    Scope s(e);
    auto* a = s.vm.NewArray(s.t, s.vm.ArrayClass(C(s.vm, elem)), n);
    if (a && init)
        for (jsize i = 0; i < n; ++i)
            a->Elements<Object*>()[i] = D(init);
    return L<jobjectArray>(s.t, a);
}

jobject JNICALL GetObjectArrayElement(JNIEnv* e, jobjectArray a, jsize i) {
    Scope s(e);
    auto* arr = static_cast<Array*>(D(a));
    if (!CheckRange(s.t, arr, i, 1))
        return nullptr;
    return L(s.t, arr->Elements<Object*>()[i]);
}

void JNICALL SetObjectArrayElement(JNIEnv* e, jobjectArray a, jsize i, jobject v) {
    Scope s(e);
    auto* arr = static_cast<Array*>(D(a));
    if (CheckRange(s.t, arr, i, 1))
        arr->Elements<Object*>()[i] = D(v);
}

void* JNICALL GetPrimitiveArrayCritical(JNIEnv* e, jarray a, jboolean* isCopy) {
    if (isCopy)
        *isCopy = JNI_FALSE;
    return PinElements(e, a);
}

void JNICALL ReleasePrimitiveArrayCritical(JNIEnv* e, jarray a, void*, jint mode) {
    if (mode != JNI_COMMIT)
        UnpinElements(e, a);
}

// Natives registration, monitors, VM

jint JNICALL RegisterNatives(JNIEnv* e, jclass c, const JNINativeMethod* methods, jint n) {
    Scope s(e);
    RClass* rc = C(s.vm, c);
    for (jint i = 0; i < n; ++i) {
        JMethod* m = rc && rc->jc ? s.vm.FindMethod(rc->jc, methods[i].name, methods[i].signature) : nullptr;
        if (!m) {
            s.vm.Throw(s.t, "java/lang/NoSuchMethodError", methods[i].name);
            return JNI_ERR;
        }
        g_registered[m->id] = methods[i].fnPtr;
        g_bound.erase(m->id);
        std::atomic_ref(m->jni).store(nullptr);
    }
    return JNI_OK;
}

jint JNICALL UnregisterNatives(JNIEnv* e, jclass c) {
    Scope s(e);
    RClass* rc = C(s.vm, c);
    if (rc && rc->jc)
        for (JMethod& m : rc->jc->methods) {
            g_registered.erase(m.id);
            g_bound.erase(m.id);
            std::atomic_ref(m.jni).store(nullptr);
        }
    return JNI_OK;
}

jint JNICALL MonitorEnter(JNIEnv* e, jobject o) {
    Scope s(e);
    s.vm.MonitorEnter(s.t, D(o));
    return 0;
}

jint JNICALL MonitorExit(JNIEnv* e, jobject o) {
    Scope s(e);
    return s.vm.MonitorExit(s.t, D(o)) ? 0 : JNI_ERR;
}

jint JNICALL GetJavaVM(JNIEnv*, JavaVM** vm) {
    *vm = &g_javaVm;
    return 0;
}

jweak JNICALL NewWeakGlobalRef(JNIEnv* e, jobject o) {
    Scope s(e);
    Object* obj = D(o);
    if (!obj)
        return nullptr;
    auto** slot = new Object*(obj);
    g_weak.push_back(slot);
    return reinterpret_cast<jweak>(reinterpret_cast<uintptr_t>(slot) | 1);
}

void JNICALL DeleteWeakGlobalRef(JNIEnv* e, jweak w) {
    if (!w)
        return;
    Scope s(e);
    auto** slot = reinterpret_cast<Object**>(reinterpret_cast<uintptr_t>(w) - 1);
    std::erase(g_weak, slot);
    delete slot;
}

jobject JNICALL NewDirectByteBuffer(JNIEnv* e, void* address, jlong capacity) {
    Scope s(e);
    return L(s.t, NewDirectBuffer(s.t, address, capacity));
}

void* JNICALL GetDirectBufferAddress(JNIEnv* e, jobject buf) {
    Scope s(e);
    Object* b = D(buf);
    return b ? reinterpret_cast<void*>(b->At<i64>(Off(s.t, "java/nio/Buffer", "address"))) : nullptr;
}

jlong JNICALL GetDirectBufferCapacity(JNIEnv* e, jobject buf) {
    Scope s(e);
    Object* b = D(buf);
    return b ? b->At<i32>(Off(s.t, "java/nio/Buffer", "capacity")) : -1;
}

jobjectRefType JNICALL GetObjectRefType(JNIEnv*, jobject o) {
    if (!o)
        return JNIInvalidRefType;
    return reinterpret_cast<uintptr_t>(o) & 1 ? JNIWeakGlobalRefType : JNILocalRefType;
}

jobject JNICALL GetModule(JNIEnv* e, jclass c) {
    Scope s(e);
    return L(s.t, s.vm.Native().ModuleOf(s.t, C(s.vm, c)));
}

jboolean JNICALL IsVirtualThread(JNIEnv*, jobject) { return JNI_FALSE; }

// Invocation interface

JNIEnv* EnvOf(VmThread& t) {
    if (!t.jniEnv)
        t.jniEnv = new EnvImpl{&g_table, &t};
    return static_cast<JNIEnv*>(t.jniEnv);
}

jint JNICALL DestroyJavaVM(JavaVM*) { return JNI_ERR; }

jint Attach(void** penv, bool daemon) {
    if (VmThread* t = CurrentThread) {
        *penv = EnvOf(*t);
        return JNI_OK;
    }
    Vm& vm = *g_vm;
    vm.Lock().lock();
    VmThread* t = vm.NewThread();
    t->stack.resize(usize(1) << 20);
    t->daemon = daemon;
    InitThreadStack(*t);
    CurrentThread = t;
    t->inNative = true;
    vm.Lock().unlock();
    *penv = EnvOf(*t);
    return JNI_OK;
}

jint JNICALL AttachCurrentThread(JavaVM*, void** penv, void*) { return Attach(penv, false); }
jint JNICALL AttachCurrentThreadAsDaemon(JavaVM*, void** penv, void*) { return Attach(penv, true); }

jint JNICALL DetachCurrentThread(JavaVM*) {
    VmThread* t = CurrentThread;
    if (!t)
        return JNI_EDETACHED;
    if (t->javaThread)
        return JNI_OK;
    Vm& vm = *g_vm;
    vm.Lock().lock();
    CurrentThread = nullptr;
    vm.ThreadExited(t);
    vm.Lock().unlock();
    return JNI_OK;
}

jint JNICALL GetEnv(JavaVM*, void** penv, jint) {
    if (VmThread* t = CurrentThread) {
        *penv = EnvOf(*t);
        return JNI_OK;
    }
    *penv = nullptr;
    return JNI_EDETACHED;
}

void BuildTables() {
    JNINativeInterface_& f = g_table;
    f.GetVersion = GetVersion;
    f.DefineClass = DefineClass;
    f.FindClass = FindClass;
    f.FromReflectedMethod = FromReflectedMethod;
    f.FromReflectedField = FromReflectedField;
    f.ToReflectedMethod = ToReflectedMethod;
    f.GetSuperclass = GetSuperclass;
    f.IsAssignableFrom = IsAssignableFrom;
    f.ToReflectedField = ToReflectedField;
    f.Throw = Throw;
    f.ThrowNew = ThrowNew;
    f.ExceptionOccurred = ExceptionOccurred;
    f.ExceptionDescribe = ExceptionDescribe;
    f.ExceptionClear = ExceptionClear;
    f.FatalError = FatalError;
    f.PushLocalFrame = PushLocalFrame;
    f.PopLocalFrame = PopLocalFrame;
    f.NewGlobalRef = NewGlobalRef;
    f.DeleteGlobalRef = DeleteGlobalRef;
    f.DeleteLocalRef = DeleteLocalRef;
    f.IsSameObject = IsSameObject;
    f.NewLocalRef = NewLocalRef;
    f.EnsureLocalCapacity = EnsureLocalCapacity;
    f.AllocObject = AllocObject;
    f.NewObject = NewObject;
    f.NewObjectV = NewObjectV;
    f.NewObjectA = NewObjectA;
    f.GetObjectClass = GetObjectClass;
    f.IsInstanceOf = IsInstanceOf;
    f.GetMethodID = GetMethodID;
#define SET_CALLS(Name)                                                                                             \
    f.Call##Name##Method = Call##Name##Method;                                                                      \
    f.Call##Name##MethodV = Call##Name##MethodV;                                                                    \
    f.Call##Name##MethodA = Call##Name##MethodA;                                                                    \
    f.CallNonvirtual##Name##Method = CallNonvirtual##Name##Method;                                                  \
    f.CallNonvirtual##Name##MethodV = CallNonvirtual##Name##MethodV;                                                \
    f.CallNonvirtual##Name##MethodA = CallNonvirtual##Name##MethodA;                                                \
    f.CallStatic##Name##Method = CallStatic##Name##Method;                                                          \
    f.CallStatic##Name##MethodV = CallStatic##Name##MethodV;                                                        \
    f.CallStatic##Name##MethodA = CallStatic##Name##MethodA;
    SET_CALLS(Object)
    SET_CALLS(Boolean)
    SET_CALLS(Byte)
    SET_CALLS(Char)
    SET_CALLS(Short)
    SET_CALLS(Int)
    SET_CALLS(Long)
    SET_CALLS(Float)
    SET_CALLS(Double)
    SET_CALLS(Void)
#undef SET_CALLS
    f.GetFieldID = GetFieldID;
    f.GetStaticMethodID = GetStaticMethodID;
    f.GetStaticFieldID = GetStaticFieldID;
#define SET_FIELDS(Name)                                                                                            \
    f.Get##Name##Field = Get##Name##Field;                                                                          \
    f.Set##Name##Field = Set##Name##Field;                                                                          \
    f.GetStatic##Name##Field = GetStatic##Name##Field;                                                              \
    f.SetStatic##Name##Field = SetStatic##Name##Field;
    SET_FIELDS(Object)
    SET_FIELDS(Boolean)
    SET_FIELDS(Byte)
    SET_FIELDS(Char)
    SET_FIELDS(Short)
    SET_FIELDS(Int)
    SET_FIELDS(Long)
    SET_FIELDS(Float)
    SET_FIELDS(Double)
#undef SET_FIELDS
#define SET_ARRAYS(Name)                                                                                            \
    f.New##Name##Array = New##Name##Array;                                                                          \
    f.Get##Name##ArrayElements = Get##Name##ArrayElements;                                                          \
    f.Release##Name##ArrayElements = Release##Name##ArrayElements;                                                  \
    f.Get##Name##ArrayRegion = Get##Name##ArrayRegion;                                                              \
    f.Set##Name##ArrayRegion = Set##Name##ArrayRegion;
    SET_ARRAYS(Boolean)
    SET_ARRAYS(Byte)
    SET_ARRAYS(Char)
    SET_ARRAYS(Short)
    SET_ARRAYS(Int)
    SET_ARRAYS(Long)
    SET_ARRAYS(Float)
    SET_ARRAYS(Double)
#undef SET_ARRAYS
    f.NewString = NewString;
    f.GetStringLength = GetStringLength;
    f.GetStringChars = GetStringChars;
    f.ReleaseStringChars = ReleaseStringChars;
    f.NewStringUTF = NewStringUTF;
    f.GetStringUTFLength = GetStringUTFLength;
    f.GetStringUTFChars = GetStringUTFChars;
    f.ReleaseStringUTFChars = ReleaseStringUTFChars;
    f.GetArrayLength = GetArrayLength;
    f.NewObjectArray = NewObjectArray;
    f.GetObjectArrayElement = GetObjectArrayElement;
    f.SetObjectArrayElement = SetObjectArrayElement;
    f.RegisterNatives = RegisterNatives;
    f.UnregisterNatives = UnregisterNatives;
    f.MonitorEnter = MonitorEnter;
    f.MonitorExit = MonitorExit;
    f.GetJavaVM = GetJavaVM;
    f.GetStringRegion = GetStringRegion;
    f.GetStringUTFRegion = GetStringUTFRegion;
    f.GetPrimitiveArrayCritical = GetPrimitiveArrayCritical;
    f.ReleasePrimitiveArrayCritical = ReleasePrimitiveArrayCritical;
    f.GetStringCritical = GetStringCritical;
    f.ReleaseStringCritical = ReleaseStringCritical;
    f.NewWeakGlobalRef = NewWeakGlobalRef;
    f.DeleteWeakGlobalRef = DeleteWeakGlobalRef;
    f.ExceptionCheck = ExceptionCheck;
    f.NewDirectByteBuffer = NewDirectByteBuffer;
    f.GetDirectBufferAddress = GetDirectBufferAddress;
    f.GetDirectBufferCapacity = GetDirectBufferCapacity;
    f.GetObjectRefType = GetObjectRefType;
    f.GetModule = GetModule;
    f.IsVirtualThread = IsVirtualThread;
    f.GetStringUTFLengthAsLong = GetStringUTFLengthAsLong;

    g_invoke.DestroyJavaVM = DestroyJavaVM;
    g_invoke.AttachCurrentThread = AttachCurrentThread;
    g_invoke.DetachCurrentThread = DetachCurrentThread;
    g_invoke.GetEnv = GetEnv;
    g_invoke.AttachCurrentThreadAsDaemon = AttachCurrentThreadAsDaemon;
}

void Setup(Vm& vm) {
    if (g_vm)
        return;
    g_vm = &vm;
    BuildTables();
}

// Win64 variadic convention: each argument passed as a double lands in both the integer and the XMM register of
// its position (and in its stack slot), so the callee finds it wherever its own signature expects it.
template <usize... I> u64 CallInt(void* fn, const u64* a, std::index_sequence<I...>) {
    return reinterpret_cast<u64 (*)(...)>(fn)(std::bit_cast<double>(a[I])...);
}

template <usize... I> u64 CallFp(void* fn, const u64* a, std::index_sequence<I...>) {
    return std::bit_cast<u64>(reinterpret_cast<double (*)(...)>(fn)(std::bit_cast<double>(a[I])...));
}

template <usize N> u64 CallN(void* fn, const u64* a, bool fp) {
    return fp ? CallFp(fn, a, std::make_index_sequence<N>{}) : CallInt(fn, a, std::make_index_sequence<N>{});
}

// a holds 64 arguments, the unused ones zero.
u64 CallNative(void* fn, const u64* a, usize n, bool fp) {
    switch (n <= 4 ? 4 : n <= 8 ? 8 : n <= 16 ? 16 : n <= 32 ? 32 : 64) {
    case 4:
        return CallN<4>(fn, a, fp);
    case 8:
        return CallN<8>(fn, a, fp);
    case 16:
        return CallN<16>(fn, a, fp);
    case 32:
        return CallN<32>(fn, a, fp);
    default:
        return CallN<64>(fn, a, fp);
    }
}

} // namespace

u64 CallNativeFunction(void* fn, const u64* a, usize n, bool fp) { return CallNative(fn, a, n, fp); }

VmThread& AttachedThread() {
    if (!CurrentThread) {
        void* env;
        Attach(&env, true);
    }
    return *CurrentThread;
}

void JniForwardWeak(const std::function<Object*(Object*)>& forward) {
    for (Object** slot : g_weak)
        if (*slot)
            *slot = forward(*slot);
}

void* Natives::FindJniEntry(JMethod* m) {
    if (auto it = g_registered.find(m->id); it != g_registered.end())
        return it->second;
    if (auto it = g_bound.find(m->id); it != g_bound.end())
        return it->second;
    SymbolTable& sym = m_vm.Sym();
    std::string shortName = "Java_" + Mangle(sym.Str(m->owner->name)) + "_" + Mangle(sym.Str(m->name));
    std::string_view desc = sym.Str(m->desc);
    std::string longName = shortName + "__" + Mangle(desc.substr(1, desc.find(')') - 1));
    for (void* lib : m_libraries) {
        auto* h = static_cast<HMODULE>(lib);
        void* fn = reinterpret_cast<void*>(GetProcAddress(h, shortName.c_str()));
        if (!fn)
            fn = reinterpret_cast<void*>(GetProcAddress(h, longName.c_str()));
        if (fn) {
            g_bound[m->id] = fn;
            return fn;
        }
    }
    return nullptr;
}

namespace {

// What a bound JNI native's calls need, fixed at its first call. Bindings are never freed: a re-registration
// leaves the old one to threads that may still read it.
struct JniBinding {
    void* fn;
    Object* mirror; // a static method's class mirror, pinned forever
    u64 refs;       // which arguments are references
    u32 argc;
    BasicType ret;
};

u64 JniResult(BasicType rt, u64 r) {
    switch (rt) {
    case BasicType::Object:
    case BasicType::Array:
        return reinterpret_cast<u64>(D(reinterpret_cast<jobject>(r)));
    case BasicType::Boolean:
        return (r & 0xff) != 0;
    case BasicType::Byte:
        return u64(i64(i8(r)));
    case BasicType::Char:
        return u16(r);
    case BasicType::Short:
        return u64(i64(i16(r)));
    case BasicType::Int:
        return u64(i64(i32(r)));
    case BasicType::Float:
        return u32(r);
    case BasicType::Void:
        return 0;
    default:
        return r;
    }
}

} // namespace

bool Natives::TryCallBound(VmThread& t, JMethod* m, const u64* args, u32 argc, u64& result) {
    auto* b = static_cast<const JniBinding*>(std::atomic_ref(m->jni).load(std::memory_order_acquire));
    if (!b || b->argc != argc || t.state.load(std::memory_order_relaxed) != u32(ThreadState::InJava))
        return false;
    Vm& vm = *t.vm;
    u64 a[64] = {};
    usize n = 0;
    a[n++] = reinterpret_cast<u64>(EnvOf(t));
    if (b->mirror)
        a[n++] = reinterpret_cast<u64>(b->mirror);
    std::copy(args, args + argc, a + n);
    n += argc;
    NativeFrame frame(t, m);
    // The thread's own lists, which a collection reads only while the thread is stopped or safe.
    usize localMark = t.jniLocals.size(), frameMark = t.jniFrames.size();
    for (u64 refs = b->refs; refs; refs &= refs - 1)
        if (u64 o = args[std::countr_zero(refs)])
            t.jniLocals.push_back(reinterpret_cast<Object*>(o));
    bool fp = b->ret == BasicType::Float || b->ret == BasicType::Double;
    ThreadState prev = vm.EnterSafe(t);
    t.inNative = true;
    u64 r = CallNative(b->fn, a, n, fp);
    t.inNative = false;
    vm.LeaveSafe(t, prev);
    r = JniResult(b->ret, r);
    t.jniLocals.resize(localMark);
    t.jniFrames.resize(frameMark);
    result = t.exception ? 0 : r;
    return true;
}

bool Natives::CallJni(VmThread& t, JMethod* m, const u64* args, u32 argc, u64& result) {
    Setup(m_vm);
    void* fn = FindJniEntry(m);
    if (!fn)
        return false;
    if (!std::atomic_ref(m->jni).load() && !m->IsSynchronized() && argc <= 60) {
        auto* b = new JniBinding{fn, nullptr, 0, argc, m->returnType};
        if (m->access & AccStatic)
            b->mirror = m_vm.Mirror(t, m_vm.Class(m->owner));
        u32 i = m->IsStatic() ? 0 : 1;
        if (!m->IsStatic())
            b->refs |= 1;
        MethodDescIterator it(m_vm.Sym().Str(m->desc));
        TypeDesc d{};
        while (it.Next(d) && i < 64) {
            if (IsReference(d.type))
                b->refs |= u64(1) << i;
            ++i; // one argument per value, longs and doubles included
        }
        if (i == argc && (b->mirror || !m->IsStatic()))
            std::atomic_ref(m->jni).store(b, std::memory_order_release);
        else
            delete b;
    }
    u64 a[64] = {};
    usize n = 0;
    a[n++] = reinterpret_cast<u64>(EnvOf(t));
    if (m->access & AccStatic)
        a[n++] = reinterpret_cast<u64>(m_vm.Mirror(t, m_vm.Class(m->owner)));
    if (n + argc > std::size(a))
        return Throw(t, "java/lang/InternalError", "too many native arguments"), result = 0, true;
    std::copy(args, args + argc, a + n);
    n += argc;
    usize localMark = t.jniLocals.size(), frameMark = t.jniFrames.size();
    Heap& heap = m_vm.GetHeap();
    for (u32 i = 0; i < argc; ++i)
        if (heap.IsObject(reinterpret_cast<void*>(args[i])))
            t.jniLocals.push_back(reinterpret_cast<Object*>(args[i]));
    BasicType rt = m->returnType;
    bool fp = rt == BasicType::Float || rt == BasicType::Double;
    u64 r;
    {
        t.inNative = true;
        Blocking b(m_vm.Lock());
        r = CallNative(fn, a, n, fp);
    }
    t.inNative = false;
    switch (rt) {
    case BasicType::Object:
    case BasicType::Array:
        r = reinterpret_cast<u64>(D(reinterpret_cast<jobject>(r)));
        break;
    case BasicType::Boolean:
        r = (r & 0xff) != 0;
        break;
    case BasicType::Byte:
        r = u64(i64(i8(r)));
        break;
    case BasicType::Char:
        r = u16(r);
        break;
    case BasicType::Short:
        r = u64(i64(i16(r)));
        break;
    case BasicType::Int:
        r = u64(i64(i32(r)));
        break;
    case BasicType::Float:
        r = u32(r);
        break;
    case BasicType::Void:
        r = 0;
        break;
    default:
        break;
    }
    t.jniLocals.resize(localMark);
    t.jniFrames.resize(frameMark);
    result = t.exception ? 0 : r;
    return true;
}

bool Natives::OnLibraryLoaded(VmThread& t, void* library) {
    Setup(m_vm);
    auto onLoad = reinterpret_cast<jint(JNICALL*)(JavaVM*, void*)>(
        GetProcAddress(static_cast<HMODULE>(library), "JNI_OnLoad"));
    if (!onLoad)
        return true;
    jint version;
    {
        t.inNative = true;
        Blocking b(m_vm.Lock());
        version = onLoad(&g_javaVm, nullptr);
    }
    t.inNative = false;
    return version > 0 && !t.exception;
}

} // namespace Rift::Runtime
