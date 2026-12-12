#pragma once

// The only place the library touches object layout. Header sizes, reference width, field offsets and write
// barriers are decided here; everything else in Lib/ goes through these accessors.

#include "Rift/Runtime/Vm.h"

#include <cstring>
#include <string>

namespace Rift::Lib {

using Runtime::Array;
using Runtime::Object;
using Runtime::RClass;
using Runtime::Vm;
using Runtime::VmThread;

// Arrays

RIFT_INLINE i32 Len(const Array* a) { return a->length; }
template <typename T> RIFT_INLINE T* Data(Array* a) { return a->Elements<T>(); }
RIFT_INLINE u8* Bytes(Array* a) { return a->Data(); }
RIFT_INLINE BasicType ElemType(const Object* a) { return a->klass->elemType; }
RIFT_INLINE bool IsArray(const Object* o) { return o->klass->isArray; }

// References stored in the heap: fields and elements of reference arrays.

using HeapRef = Object*;

RIFT_INLINE Object* LoadRef(Object* o, u32 offset) { return o->At<HeapRef>(offset); }
RIFT_INLINE void StoreRef(Object* o, u32 offset, Object* v) { o->At<HeapRef>(offset) = v; }
RIFT_INLINE Object* LoadElem(Array* a, i32 i) { return a->Elements<HeapRef>()[i]; }
RIFT_INLINE void StoreElem(Array* a, i32 i, Object* v) { a->Elements<HeapRef>()[i] = v; }
// Copies reference elements between arrays, overlapping allowed.
RIFT_INLINE void MoveElems(Array* dst, i32 dp, Array* src, i32 sp, i32 n) {
    std::memmove(dst->Elements<HeapRef>() + dp, src->Elements<HeapRef>() + sp, usize(n) * sizeof(HeapRef));
}
RIFT_INLINE void FillElems(Array* a, i32 from, i32 to, Object* v) {
    HeapRef* p = a->Elements<HeapRef>();
    for (i32 i = from; i < to; ++i)
        p[i] = v;
}

template <typename T> RIFT_INLINE T& Field(Object* o, u32 offset) { return o->At<T>(offset); }

// Offsets of fields the library reads directly, resolved on first use.
struct Layout {
    u32 strValue, strCoder, strHash, strHashIsZero;
    u32 asbValue, asbCoder, asbCount, asbMaybeLatin1;
};

namespace Detail {
extern Layout g_layout;
extern bool g_layoutReady;
void InitLayout();
} // namespace Detail

RIFT_INLINE const Layout& L() {
    if (!Detail::g_layoutReady) [[unlikely]]
        Detail::InitLayout();
    return Detail::g_layout;
}

// java.lang.String

inline constexpr u8 Latin1 = 0;
inline constexpr u8 Utf16 = 1;

RIFT_INLINE Array* StrValue(Object* s) { return static_cast<Array*>(LoadRef(s, L().strValue)); }
RIFT_INLINE u8 StrCoder(Object* s) { return Field<u8>(s, L().strCoder); }
RIFT_INLINE i32 StrLength(Object* s) { return Len(StrValue(s)) >> StrCoder(s); }
bool IsString(Object* o);

// Class.getName() of a class: dotted, arrays in descriptor form.
std::string ExternalName(const RClass* c);
// The Java name of a primitive element type, e.g. "int".
std::string_view PrimitiveName(BasicType t);
bool IsAssignable(VmThread& t, RClass* from, RClass* to);

// Allocation. Every allocation may collect: callers re-derive interior pointers from object references afterwards.

Array* NewPrimitiveArray(VmThread& t, BasicType type, i32 length);
// A string over a fresh value array; null with a pending exception on failure.
Object* NewString(VmThread& t, Array* value, u8 coder);
Object* NewLatin1(VmThread& t, const u8* chars, i32 n);
Object* NewUtf16(VmThread& t, const char16_t* chars, i32 n);
Object* NewStringAscii(VmThread& t, std::string_view s);

// Exceptions with the JDK's messages. All return 0 so natives can `return ThrowX(...)`.
u64 Throw(VmThread& t, std::string_view cls, std::string_view msg = {});
u64 ThrowNpe(VmThread& t, std::string_view msg = {});
// The helpful NullPointerException messages HotSpot derives from the bytecode of the replaced method.
std::string NpeCall(std::string_view method, std::string_view local);
std::string NpeField(std::string_view field, std::string_view local);
u64 ThrowOob(VmThread& t, std::string_view cls, std::string_view msg);

} // namespace Rift::Lib
