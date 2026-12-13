#include "Rift/Lib/Core/Abi.h"
#include "Rift/Lib/Core/Tables.h"
#include "Rift/Lib/Natives/Support.h"
#include "Rift/Lib/Util/ArrayOps.h"

#include <format>

using namespace Rift;
using namespace Rift::Lib;

namespace {

constexpr std::string_view Ase = "java/lang/ArrayStoreException";

std::string TypeName(const RClass* c) {
    return c->elemType == BasicType::Object || c->elemType == BasicType::Array ? std::string("object array")
                                                                              : std::string(PrimitiveName(c->elemType));
}

bool IsRefArray(const RClass* c) { return c->elemType == BasicType::Object || c->elemType == BasicType::Array; }

} // namespace

// System.arraycopy with HotSpot's checks, in its order and with its messages.
void Rift::Lib::ArrayCopy(VmThread* t, Object* so, i32 sp, Object* dobj, i32 dp, i32 len) {
    if (so && dobj && so->klass == dobj->klass && so->klass->isArray && (sp | dp | len) >= 0) {
        auto* s = static_cast<Array*>(so);
        auto* d = static_cast<Array*>(dobj);
        if (u32(len) + u32(sp) <= u32(Len(s)) && u32(len) + u32(dp) <= u32(Len(d))) [[likely]] {
            if (IsRefArray(so->klass)) {
                MoveElems(d, dp, s, sp, len);
            } else {
                u32 shift = so->klass->elemShift;
                std::memmove(Bytes(d) + (usize(dp) << shift), Bytes(s) + (usize(sp) << shift), usize(len) << shift);
            }
            return;
        }
    }
    if (!so || !dobj) {
        Runtime::ArrayCopyFails(*t, "java/lang/NullPointerException");
        return;
    }
    RClass* sc = so->klass;
    RClass* dc = dobj->klass;
    if (!sc->isArray) {
        Runtime::ArrayCopyFails(*t, Ase, std::format("arraycopy: source type {} is not an array", ExternalName(sc)));
        return;
    }
    if (!dc->isArray) {
        Runtime::ArrayCopyFails(*t, Ase, std::format("arraycopy: destination type {} is not an array", ExternalName(dc)));
        return;
    }
    bool sRef = IsRefArray(sc), dRef = IsRefArray(dc);
    if (sRef != dRef || (!sRef && sc->elemType != dc->elemType)) {
        Runtime::ArrayCopyFails(*t, Ase, std::format("arraycopy: type mismatch: can not copy {}[] into {}[]", TypeName(sc), TypeName(dc)));
        return;
    }
    auto* s = static_cast<Array*>(so);
    auto* d = static_cast<Array*>(dobj);
    constexpr std::string_view Oob = "java/lang/ArrayIndexOutOfBoundsException";
    if (sp < 0) {
        Runtime::ArrayCopyFails(*t, Oob, std::format("arraycopy: source index {} out of bounds for {}[{}]", sp, TypeName(sc), Len(s)));
        return;
    }
    if (dp < 0) {
        Runtime::ArrayCopyFails(*t, Oob, std::format("arraycopy: destination index {} out of bounds for {}[{}]", dp, TypeName(dc), Len(d)));
        return;
    }
    if (len < 0) {
        Runtime::ArrayCopyFails(*t, Oob, std::format("arraycopy: length {} is negative", len));
        return;
    }
    if (u32(len) + u32(sp) > u32(Len(s))) {
        Runtime::ArrayCopyFails(*t, Oob, std::format("arraycopy: last source index {} out of bounds for {}[{}]", u32(len) + u32(sp),
                                   TypeName(sc), Len(s)));
        return;
    }
    if (u32(len) + u32(dp) > u32(Len(d))) {
        Runtime::ArrayCopyFails(*t, Oob, std::format("arraycopy: last destination index {} out of bounds for {}[{}]", u32(len) + u32(dp),
                                   TypeName(dc), Len(d)));
        return;
    }
    if (len == 0)
        return;
    if (!sRef) {
        u32 shift = sc->elemShift;
        std::memmove(Bytes(d) + (usize(dp) << shift), Bytes(s) + (usize(sp) << shift), usize(len) << shift);
        return;
    }
    if (s == d || sc == dc || IsAssignable(*t, sc->component, dc->component)) {
        MoveElems(d, dp, s, sp, len);
        return;
    }
    RClass* bound = dc->component;
    for (i32 i = 0; i < len; ++i) {
        Object* o = LoadElem(s, sp + i);
        if (o && !IsAssignable(*t, o->klass, bound)) {
            if (!IsAssignable(*t, bound, sc->component))
                Runtime::ArrayCopyFails(*t, Ase, std::format("arraycopy: type mismatch: can not copy {}[] into {}[]",
                                           ExternalName(sc->component), ExternalName(bound)));
            else
                Runtime::ArrayCopyFails(*t, Ase, std::format("arraycopy: element type mismatch: can not cast one of the elements of {}[] "
                                           "to the type of the destination array, {}",
                                           ExternalName(sc->component), ExternalName(bound)));
            return;
        }
        StoreElem(d, dp + i, o);
    }
}

namespace Rift::Lib {

std::span<const LibIntrinsic> SystemIntrinsics() {
    static const LibIntrinsic table[] = {
        Entry<ArrayCopy>("java/lang/System", "arraycopy", "(Ljava/lang/Object;ILjava/lang/Object;II)V",
                         NoAlloc | WritesArgs | MayThrowNpe | MayThrowAioobe | MayThrowOther,
                         "java/lang/NullPointerException,java/lang/ArrayIndexOutOfBoundsException,"
                         "java/lang/ArrayStoreException"),
    };
    return table;
}

} // namespace Rift::Lib
