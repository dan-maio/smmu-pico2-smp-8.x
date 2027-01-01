#pragma once
/**
 * @file rt_memory.hpp
 * @brief operator new and delete for types with a larger alignment than usual.
 *
 * The block is got with the usual new, a little larger; the word before the
 * object says where the block starts. The same code serves the board and QEMU.
 */
#include <cstddef>
#include <cstdint>

namespace agy {

inline void* new_aligned(size_t bytes, size_t align, void* (*get)(size_t)) noexcept {
    if (align < sizeof(void*)) align = sizeof(void*);
    const size_t extra = align - 1u + sizeof(void*);
    if ((align & (align - 1u)) != 0u || bytes > SIZE_MAX - extra) return nullptr;
    void* block = get(bytes + extra);
    if (!block) return nullptr;
    const uintptr_t p = (reinterpret_cast<uintptr_t>(block) + extra) & ~uintptr_t(align - 1u);
    reinterpret_cast<void**>(p)[-1] = block;
    return reinterpret_cast<void*>(p);
}

inline void delete_aligned(void* p, void (*put)(void*)) noexcept {
    if (p) put(static_cast<void**>(p)[-1]);
}

/// printf and its family turn a double into text with memory that all threads
/// share (newlib), so only one may do it at a time. Does this text need it?
inline bool prints_double(const char* fmt) noexcept {
    for (; *fmt; ++fmt) {
        if (*fmt != '%') continue;
        ++fmt;
        while (*fmt && ((*fmt >= '0' && *fmt <= '9') || *fmt == '.' || *fmt == '*' || *fmt == '-' || *fmt == '+' ||
                        *fmt == ' ' || *fmt == '#' || *fmt == 'l' || *fmt == 'L' || *fmt == 'h' || *fmt == 'z' ||
                        *fmt == 'j' || *fmt == 't')) {
            ++fmt;
        }
        if (!*fmt) return false;
        const char c = static_cast<char>(*fmt | 0x20);
        if (c == 'a' || (c >= 'e' && c <= 'g')) return true;
    }
    return false;
}

} // namespace agy
