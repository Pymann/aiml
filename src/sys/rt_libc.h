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

#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

/* printf/scanf-style wrappers keep the compiler's format checking. */
#if defined(__GNUC__) || defined(__clang__)
#define AIML_RT_PRINTF_FORMAT(fmt_index, first_arg) __attribute__((format(printf, fmt_index, first_arg)))
#define AIML_RT_SCANF_FORMAT(fmt_index, first_arg) __attribute__((format(scanf, fmt_index, first_arg)))
#else
#define AIML_RT_PRINTF_FORMAT(fmt_index, first_arg)
#define AIML_RT_SCANF_FORMAT(fmt_index, first_arg)
#endif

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

/* ── stdio streams ──────────────────────────────────────────────────────── */

inline std::FILE* file_open(const char* path, const char* mode) { return std::fopen(path, mode); }
inline int file_close(std::FILE* stream) { return std::fclose(stream); }
inline std::size_t file_read(void* dst, std::size_t size, std::size_t count, std::FILE* stream) {
    return std::fread(dst, size, count, stream);
}
inline std::size_t file_write(const void* src, std::size_t size, std::size_t count, std::FILE* stream) {
    return std::fwrite(src, size, count, stream);
}
inline int file_seek(std::FILE* stream, long offset, int origin) { return std::fseek(stream, offset, origin); }
inline long file_tell(std::FILE* stream) { return std::ftell(stream); }
inline void file_rewind(std::FILE* stream) { std::rewind(stream); }
inline int file_flush(std::FILE* stream) { return std::fflush(stream); }
inline int file_error(std::FILE* stream) { return std::ferror(stream); }
inline int file_at_end(std::FILE* stream) { return std::feof(stream); }
inline char* file_get_text(char* dst, int count, std::FILE* stream) { return std::fgets(dst, count, stream); }
inline int file_get_char(std::FILE* stream) { return std::fgetc(stream); }
inline int file_put_text(const char* text, std::FILE* stream) { return std::fputs(text, stream); }

inline int file_vprint(std::FILE* stream, const char* format, std::va_list args) AIML_RT_PRINTF_FORMAT(2, 0);
inline int file_vprint(std::FILE* stream, const char* format, std::va_list args) {
    return std::vfprintf(stream, format, args);
}
inline int file_print(std::FILE* stream, const char* format, ...) AIML_RT_PRINTF_FORMAT(2, 3);
inline int file_print(std::FILE* stream, const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    const int written = std::vfprintf(stream, format, args);
    va_end(args);
    return written;
}
inline int out_print(const char* format, ...) AIML_RT_PRINTF_FORMAT(1, 2);
inline int out_print(const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    const int written = std::vprintf(format, args);
    va_end(args);
    return written;
}
inline int text_format(char* dst, std::size_t capacity, const char* format, ...) AIML_RT_PRINTF_FORMAT(3, 4);
inline int text_format(char* dst, std::size_t capacity, const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    const int written = std::vsnprintf(dst, capacity, format, args);
    va_end(args);
    return written;
}
inline int file_scan(std::FILE* stream, const char* format, ...) AIML_RT_SCANF_FORMAT(2, 3);
inline int file_scan(std::FILE* stream, const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    const int matched = std::vfscanf(stream, format, args);
    va_end(args);
    return matched;
}
inline int text_scan(const char* text, const char* format, ...) AIML_RT_SCANF_FORMAT(2, 3);
inline int text_scan(const char* text, const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    const int matched = std::vsscanf(text, format, args);
    va_end(args);
    return matched;
}

/* ── errno ──────────────────────────────────────────────────────────────── */

/* The calling thread's errno, as the last C library call left it. */
inline int last_error() { return errno; }
inline void set_last_error(int code) { errno = code; }

}  // namespace rt
}  // namespace aiml
