/*
 * rt_libc.h — the runtime's one door to the C library.
 *
 * The C-ABI runtime (src/sys) calls the C library only through these thin
 * inline wrappers.  They forward one to one, so the generated code is the
 * same as with the direct calls; what they buy is a single place that knows
 * about the C library:
 *   - a static-analysis finding on a C library function (dynamic memory,
 *     stdio, string functions, errno) is reported here once instead of at
 *     every call site, and can be justified or suppressed here;
 *   - a target without a C library, or one with its own allocator, replaces
 *     the bodies below without touching the call sites.
 *
 * Memory obtained from mem_alloc / mem_alloc_zeroed / mem_resize is released
 * with mem_release, and it stays interchangeable with malloc/free: the compiled
 * AIML code and the C libraries the runtime talks to allocate and free the
 * same blocks.
 */
#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace aiml {
namespace rt {

/* ── dynamic memory ─────────────────────────────────────────────────────── */

inline void* mem_alloc(std::size_t bytes) { return std::malloc(bytes); }
inline void* mem_alloc_zeroed(std::size_t count, std::size_t size) { return std::calloc(count, size); }
inline void* mem_resize(void* block, std::size_t bytes) { return std::realloc(block, bytes); }
inline void mem_release(void* block) { std::free(block); }

/* ── byte blocks ────────────────────────────────────────────────────────── */

inline void* mem_copy(void* dst, const void* src, std::size_t bytes) { return std::memcpy(dst, src, bytes); }
inline void* mem_move(void* dst, const void* src, std::size_t bytes) { return std::memmove(dst, src, bytes); }
inline void* mem_fill(void* dst, int value, std::size_t bytes) { return std::memset(dst, value, bytes); }
inline int mem_compare(const void* lhs, const void* rhs, std::size_t bytes) { return std::memcmp(lhs, rhs, bytes); }
inline const void* mem_find_byte(const void* block, int value, std::size_t bytes) { return std::memchr(block, value, bytes); }
inline void* mem_find_byte(void* block, int value, std::size_t bytes) { return std::memchr(block, value, bytes); }

/* ── NUL-terminated strings ─────────────────────────────────────────────── */

inline std::size_t str_length(const char* text) { return std::strlen(text); }
inline int str_compare(const char* lhs, const char* rhs) { return std::strcmp(lhs, rhs); }
inline int str_compare_n(const char* lhs, const char* rhs, std::size_t count) { return std::strncmp(lhs, rhs, count); }
inline const char* str_find_char(const char* text, int value) { return std::strchr(text, value); }
inline char* str_find_char(char* text, int value) { return std::strchr(text, value); }
inline const char* str_find_last_char(const char* text, int value) { return std::strrchr(text, value); }
inline char* str_find_last_char(char* text, int value) { return std::strrchr(text, value); }
inline const char* str_find(const char* text, const char* needle) { return std::strstr(text, needle); }
inline char* str_find(char* text, const char* needle) { return std::strstr(text, needle); }
/* POSIX strdup: a mem_alloc'd copy, released with mem_release. */
inline char* str_duplicate(const char* text) { return ::strdup(text); }

}  // namespace rt
}  // namespace aiml
