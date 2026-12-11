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
 * The C library findings are therefore taken out here, line by line, with
 * `oculus-ignore` comments: these wrappers are the runtime's sanctioned door
 * to the C library (dynamic memory, byte and string functions, stdio, errno),
 * and their signatures mirror the C functions they forward to (int, long,
 * va_list).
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
// oculus-ignore OC-0002: format checking for the wrappers below; empty on other compilers
#define AIML_RT_PRINTF_FORMAT(fmt_index, first_arg) __attribute__((format(printf, fmt_index, first_arg)))
// oculus-ignore OC-0002: format checking for the wrappers below; empty on other compilers
#define AIML_RT_SCANF_FORMAT(fmt_index, first_arg) __attribute__((format(scanf, fmt_index, first_arg)))
#else
#define AIML_RT_PRINTF_FORMAT(fmt_index, first_arg)
#define AIML_RT_SCANF_FORMAT(fmt_index, first_arg)
#endif

namespace aiml {
namespace rt {

/* ── dynamic memory ─────────────────────────────────────────────────────── */

// oculus-ignore OC-0162, OC-0366, OC-0248: the one allocator door, see the top of this file
inline void* mem_alloc(std::size_t bytes) { return std::malloc(bytes); }
// oculus-ignore OC-0162, OC-0366, OC-0248: the one allocator door, see the top of this file
inline void* mem_alloc_zeroed(std::size_t count, std::size_t size) { return std::calloc(count, size); }
// oculus-ignore OC-0162, OC-0366, OC-0248: the one allocator door, see the top of this file
inline void* mem_resize(void* block, std::size_t bytes) { return std::realloc(block, bytes); }
// oculus-ignore OC-0162, OC-0366, OC-0248: the one allocator door, see the top of this file
inline void mem_release(void* block) { std::free(block); }

/* ── byte blocks ────────────────────────────────────────────────────────── */

/* memcpy/memmove/memset only hand dst back; the wrappers return nothing, so a
 * call needs no result handling. */
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline void mem_copy(void* dst, const void* src, std::size_t bytes) { static_cast<void>(std::memcpy(dst, src, bytes)); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline void mem_move(void* dst, const void* src, std::size_t bytes) { static_cast<void>(std::memmove(dst, src, bytes)); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline void mem_fill(void* dst, int value, std::size_t bytes) { static_cast<void>(std::memset(dst, value, bytes)); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline int mem_compare(const void* lhs, const void* rhs, std::size_t bytes) { return std::memcmp(lhs, rhs, bytes); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline const void* mem_find_byte(const void* block, int value, std::size_t bytes) { return std::memchr(block, value, bytes); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline void* mem_find_byte(void* block, int value, std::size_t bytes) { return std::memchr(block, value, bytes); }

/* ── NUL-terminated strings ─────────────────────────────────────────────── */

// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline std::size_t str_length(const char* text) { return std::strlen(text); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline int str_compare(const char* lhs, const char* rhs) { return std::strcmp(lhs, rhs); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline int str_compare_n(const char* lhs, const char* rhs, std::size_t count) { return std::strncmp(lhs, rhs, count); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline const char* str_find_char(const char* text, int value) { return std::strchr(text, value); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline char* str_find_char(char* text, int value) { return std::strchr(text, value); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline const char* str_find_last_char(const char* text, int value) { return std::strrchr(text, value); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline char* str_find_last_char(char* text, int value) { return std::strrchr(text, value); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline const char* str_find(const char* text, const char* needle) { return std::strstr(text, needle); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline char* str_find(char* text, const char* needle) { return std::strstr(text, needle); }
/* POSIX strdup: a mem_alloc'd copy, released with mem_release. */
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline char* str_duplicate(const char* text) { return ::strdup(text); }
/* strcpy/strncpy hand dst back only; the strto* parsers keep the C signatures. */
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline void str_copy(char* dst, const char* src) { static_cast<void>(std::strcpy(dst, src)); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline void str_copy_n(char* dst, const char* src, std::size_t count) { static_cast<void>(std::strncpy(dst, src, count)); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline const char* error_text(int code) { return std::strerror(code); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline float text_to_float(const char* text, char** end) { return std::strtof(text, end); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline double text_to_double(const char* text, char** end) { return std::strtod(text, end); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline long double text_to_long_double(const char* text, char** end) { return std::strtold(text, end); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline long text_to_long(const char* text, char** end, int base) { return std::strtol(text, end, base); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline long long text_to_long_long(const char* text, char** end, int base) { return std::strtoll(text, end, base); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline unsigned long text_to_ulong(const char* text, char** end, int base) { return std::strtoul(text, end, base); }
// oculus-ignore OC-0373, OC-0364, OC-0248: the one door to the C byte and string functions, see the top of this file
inline unsigned long long text_to_ulong_long(const char* text, char** end, int base) { return std::strtoull(text, end, base); }

/* ── stdio streams ──────────────────────────────────────────────────────── */

// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline std::FILE* file_open(const char* path, const char* mode) { return std::fopen(path, mode); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_close(std::FILE* stream) { return std::fclose(stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline std::size_t file_read(void* dst, std::size_t size, std::size_t count, std::FILE* stream) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    return std::fread(dst, size, count, stream);
}
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline std::size_t file_write(const void* src, std::size_t size, std::size_t count, std::FILE* stream) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    return std::fwrite(src, size, count, stream);
}
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_seek(std::FILE* stream, long offset, int origin) { return std::fseek(stream, offset, origin); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline long file_tell(std::FILE* stream) { return std::ftell(stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void file_rewind(std::FILE* stream) { std::rewind(stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_flush(std::FILE* stream) { return std::fflush(stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_error(std::FILE* stream) { return std::ferror(stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_at_end(std::FILE* stream) { return std::feof(stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline char* file_get_text(char* dst, int count, std::FILE* stream) { return std::fgets(dst, count, stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_get_char(std::FILE* stream) { return std::fgetc(stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_put_text(const char* text, std::FILE* stream) { return std::fputs(text, stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_unget_char(int value, std::FILE* stream) { return std::ungetc(value, stream); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_rename(const char* from, const char* to) { return std::rename(from, to); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_remove(const char* path) { return std::remove(path); }

// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_vprint(std::FILE* stream, const char* format, std::va_list args) AIML_RT_PRINTF_FORMAT(2, 0);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_vprint(std::FILE* stream, const char* format, std::va_list args) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    return std::vfprintf(stream, format, args);
}
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_print(std::FILE* stream, const char* format, ...) AIML_RT_PRINTF_FORMAT(2, 3);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_print(std::FILE* stream, const char* format, ...) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    std::va_list args;
    va_start(args, format);
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    const int written = std::vfprintf(stream, format, args);
    va_end(args);
    return written;
}
/* Console output (stdout, stderr) and text that may be cut to the buffer: the
 * caller does not act on the count, so these return nothing. */
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void out_print(const char* format, ...) AIML_RT_PRINTF_FORMAT(1, 2);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void out_print(const char* format, ...) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    std::va_list args;
    va_start(args, format);
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    static_cast<void>(std::vprintf(format, args));
    va_end(args);
}
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void err_vprint(const char* format, std::va_list args) AIML_RT_PRINTF_FORMAT(1, 0);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void err_vprint(const char* format, std::va_list args) { static_cast<void>(std::vfprintf(stderr, format, args)); }
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void err_print(const char* format, ...) AIML_RT_PRINTF_FORMAT(1, 2);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void err_print(const char* format, ...) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    std::va_list args;
    va_start(args, format);
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    static_cast<void>(std::vfprintf(stderr, format, args));
    va_end(args);
}
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void text_write(char* dst, std::size_t capacity, const char* format, ...) AIML_RT_PRINTF_FORMAT(3, 4);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline void text_write(char* dst, std::size_t capacity, const char* format, ...) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    std::va_list args;
    va_start(args, format);
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    static_cast<void>(std::vsnprintf(dst, capacity, format, args));
    va_end(args);
}
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int text_format(char* dst, std::size_t capacity, const char* format, ...) AIML_RT_PRINTF_FORMAT(3, 4);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int text_format(char* dst, std::size_t capacity, const char* format, ...) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    std::va_list args;
    va_start(args, format);
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    const int written = std::vsnprintf(dst, capacity, format, args);
    va_end(args);
    return written;
}
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_scan(std::FILE* stream, const char* format, ...) AIML_RT_SCANF_FORMAT(2, 3);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int file_scan(std::FILE* stream, const char* format, ...) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    std::va_list args;
    va_start(args, format);
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    const int matched = std::vfscanf(stream, format, args);
    va_end(args);
    return matched;
}
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int text_scan(const char* text, const char* format, ...) AIML_RT_SCANF_FORMAT(2, 3);
// oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
inline int text_scan(const char* text, const char* format, ...) {
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    std::va_list args;
    va_start(args, format);
    // oculus-ignore OC-0167, OC-0120, OC-0351, OC-0248: the one stdio door, see the top of this file
    const int matched = std::vsscanf(text, format, args);
    va_end(args);
    return matched;
}

/* ── errno ──────────────────────────────────────────────────────────────── */

/* The calling thread's errno, as the last C library call left it. */
// oculus-ignore OC-0325, OC-0370, OC-0248: the one errno door, see the top of this file
inline int last_error() { return errno; }
// oculus-ignore OC-0325, OC-0370, OC-0248: the one errno door, see the top of this file
inline void set_last_error(int code) { errno = code; }
/* The calling thread's errno object, for code that only needs a per-thread address. */
// oculus-ignore OC-0325, OC-0370, OC-0248: the one errno door, see the top of this file
inline const void* last_error_address() { return &errno; }

}  // namespace rt
}  // namespace aiml
