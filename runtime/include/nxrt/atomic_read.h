// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <bit>
#include <type_traits>

// MSVC's <atomic> gives even scalar and pointer operations the cx16
// target under clang-cl. Match it at small lookup functions so their
// standard loads can inline without changing the target for other code.
#if defined(__clang__) && defined(_MSC_VER) && defined(_M_X64) && !defined(_M_ARM64EC)
#define NXRT_ATOMIC_TARGET [[gnu::target("cx16")]]
#else
#define NXRT_ATOMIC_TARGET
#endif

namespace nxrt {
// clang-cl can outline even a single word load and pass its order at run time.
// Keep the order constant at the instruction. Each use must still perform
// the actual ordered load, including the guard and epoch probes.
template<std::memory_order order = std::memory_order_seq_cst, class T>
[[nodiscard]] __forceinline T atomic_read(const std::atomic<T>& value) noexcept {
    static_assert(std::is_unsigned_v<T> || std::is_enum_v<T>);
    static_assert(order == std::memory_order_seq_cst || order == std::memory_order_acquire ||
                  order == std::memory_order_relaxed);
#if defined(__clang__) && defined(_MSC_VER) && defined(_M_X64)
    // Load the atomic object itself, without aliasing shared storage
    // through an integer pointer. Only decode a local copy.
    using Word = std::atomic<T>;
    static_assert(Word::is_always_lock_free && sizeof(Word) == sizeof(T) && alignof(Word) >= alignof(T));
    constexpr T sample = [] {
        if constexpr (std::is_enum_v<T> || std::is_same_v<T, bool>) return T{1};
        else return T(0x0123456789abcdefULL);
    }();
    static_assert(std::bit_cast<T>(Word{T{}}) == T{} && std::bit_cast<T>(Word{sample}) == sample);
    // Avoid the outlined default constructor. The load overwrites the
    // whole scratch object before it is read.
    Word local = std::bit_cast<Word>(T{});
    constexpr int builtin = order == std::memory_order_seq_cst ? __ATOMIC_SEQ_CST :
                            order == std::memory_order_acquire ? __ATOMIC_ACQUIRE : __ATOMIC_RELAXED;
    __atomic_load(&value, &local, builtin);
    return std::bit_cast<T>(local);
#else
    return value.load(order);
#endif
}
}
