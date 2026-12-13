#pragma once

#include "Rift/Lib/Core/Access.h"
#include "Rift/Lib/Natives/Natives.h"

#include <bit>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace Rift::Lib {

// Properties of a library leaf the compiler may rely on.
enum LibFlag : u32 {
    Pure = 1 << 0,           // result depends only on scalar arguments
    NoThrow = 1 << 1,        // never raises; arguments were validated by the Java caller
    NoAlloc = 1 << 2,        // never allocates, except to raise one of its declared exceptions
    NoSafepoint = 1 << 3,    // never collects, blocks or calls back into the VM
    ReadsArrayOnly = 1 << 4, // reads only the contents of its array arguments
    WritesArgs = 1 << 5,     // writes only into memory of its reference arguments
    MayThrowNpe = 1 << 6,
    MayThrowAioobe = 1 << 7, // ArrayIndexOutOfBounds or StringIndexOutOfBounds, see exception
    MayThrowOther = 1 << 8,
    Inlinable = 1 << 9,      // a few instructions: lower inline instead of calling
    NeedsThread = 1 << 10,   // first parameter is the VmThread*; raises by setting its pending exception
    ReadsHeap = 1 << 11,     // reads fields of its reference arguments
    WritesHeap = 1 << 12,    // writes fields of its reference arguments (e.g. cached hashes)
    // Exported to the compiler only: behind today's native-call transition the Java code is faster, so the
    // interpreter and JIT keep running it until compiled code calls the leaf directly.
    TableOnly = 1 << 13,
};

inline constexpr u32 Leaf = NoThrow | NoAlloc | NoSafepoint;
inline constexpr u32 PureLeaf = Leaf | Pure;
inline constexpr u32 ArrayLeaf = Leaf | ReadsArrayOnly;

// A Java method implemented by a C++ function. `leaf` has the C ABI and takes the Java arguments in order (the
// receiver first for instance methods): int/short/byte/char/boolean as i32/i16/i8/u16/bool, long as i64,
// float/double as f32/f64, references as Object* (or Array*). With NeedsThread a VmThread* comes first.
// `native` is the same function behind the interpreter's argument-slot convention.
struct LibIntrinsic {
    std::string_view owner;
    std::string_view name;
    std::string_view desc;
    const void* leaf;
    Runtime::NativeFn native;
    u32 flags;
    const char* exception; // exception classes the leaf may raise, comma-separated; null if none
};

namespace Detail {

template <typename T> RIFT_INLINE T Decode(u64 v) {
    if constexpr (std::is_same_v<T, bool>)
        return (v & 1) != 0;
    else if constexpr (std::is_same_v<T, f32>)
        return std::bit_cast<f32>(u32(v));
    else if constexpr (std::is_same_v<T, f64>)
        return std::bit_cast<f64>(v);
    else if constexpr (std::is_pointer_v<T>)
        return reinterpret_cast<T>(v);
    else
        return T(v);
}

template <typename T> RIFT_INLINE u64 Encode(T v) {
    if constexpr (std::is_same_v<T, bool>)
        return v ? 1 : 0;
    else if constexpr (std::is_same_v<T, f32>)
        return u64(std::bit_cast<u32>(v));
    else if constexpr (std::is_same_v<T, f64>)
        return std::bit_cast<u64>(v);
    else if constexpr (std::is_pointer_v<T>)
        return reinterpret_cast<u64>(v);
    else if constexpr (std::is_signed_v<T>)
        return u64(i64(v));
    else
        return u64(v);
}

template <typename F> struct Sig;
template <typename R, typename... A> struct Sig<R (*)(A...)> {
    using Ret = R;
    using Args = std::tuple<A...>;
    static constexpr usize Count = sizeof...(A);
};

template <typename Args> constexpr bool TakesThread() {
    if constexpr (std::tuple_size_v<Args> == 0)
        return false;
    else
        return std::is_same_v<std::tuple_element_t<0, Args>, VmThread*>;
}

template <auto F, usize... I> RIFT_INLINE u64 Call(VmThread& t, const u64* a, std::index_sequence<I...>) {
    using S = Sig<decltype(F)>;
    using Args = typename S::Args;
    constexpr usize Skip = TakesThread<Args>() ? 1 : 0;
    auto arg = [&]<usize J>() {
        using T = std::tuple_element_t<J, Args>;
        if constexpr (J < Skip)
            return &t;
        else
            return Decode<T>(a[J - Skip]);
    };
    if constexpr (std::is_void_v<typename S::Ret>) {
        F(arg.template operator()<I>()...);
        return 0;
    } else {
        return Encode(F(arg.template operator()<I>()...));
    }
}

template <auto F> u64 Adapt(VmThread& t, const u64* a) {
    return Call<F>(t, a, std::make_index_sequence<Sig<decltype(F)>::Count>{});
}

} // namespace Detail

template <auto F>
LibIntrinsic Entry(std::string_view owner, std::string_view name, std::string_view desc, u32 flags,
                   const char* exception = nullptr) {
    if constexpr (Detail::TakesThread<typename Detail::Sig<decltype(F)>::Args>())
        flags |= NeedsThread;
    return {owner, name, desc, reinterpret_cast<const void*>(F), &Detail::Adapt<F>, flags, exception};
}

inline constexpr const char* Npe = "java/lang/NullPointerException";
inline constexpr const char* Aioobe = "java/lang/ArrayIndexOutOfBoundsException";
inline constexpr const char* Sioobe = "java/lang/StringIndexOutOfBoundsException";

} // namespace Rift::Lib
