#pragma once

#include "Rift/Support/Types.h"

#include <cstring>
#include <new>
#include <string_view>
#include <type_traits>
#include <utility>

namespace Rift {

class Arena {
public:
    explicit Arena(usize chunkSize = 64 * 1024) : m_chunkSize(chunkSize) {}
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    ~Arena();

    RIFT_INLINE void* Allocate(usize size, usize align = alignof(std::max_align_t)) {
        auto p = (reinterpret_cast<uintptr_t>(m_cursor) + align - 1) & ~(uintptr_t(align) - 1);
        if (p + size > reinterpret_cast<uintptr_t>(m_end)) [[unlikely]]
            return AllocateSlow(size, align);
        m_cursor = reinterpret_cast<u8*>(p + size);
        return reinterpret_cast<void*>(p);
    }

    template <typename T, typename... Args> T* New(Args&&... args) {
        static_assert(std::is_trivially_destructible_v<T>, "arena objects are never destroyed");
        return new (Allocate(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
    }

    template <typename T> T* NewArray(usize n) {
        static_assert(std::is_trivially_destructible_v<T>);
        auto* p = static_cast<T*>(Allocate(sizeof(T) * n, alignof(T)));
        for (usize i = 0; i < n; ++i)
            new (p + i) T();
        return p;
    }

    std::string_view Copy(std::string_view s) {
        auto* p = static_cast<char*>(Allocate(s.size() + 1, 1));
        std::memcpy(p, s.data(), s.size());
        p[s.size()] = 0;
        return {p, s.size()};
    }

    usize BytesAllocated() const { return m_total; }

private:
    void* AllocateSlow(usize size, usize align);

    struct Chunk {
        Chunk* next;
    };

    u8* m_cursor = nullptr;
    u8* m_end = nullptr;
    Chunk* m_chunks = nullptr;
    usize m_chunkSize;
    usize m_total = 0;
};

} // namespace Rift
