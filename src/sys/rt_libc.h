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

namespace aiml {
namespace rt {

/* ── dynamic memory ─────────────────────────────────────────────────────── */

inline void* mem_alloc(std::size_t bytes) { return std::malloc(bytes); }
inline void* mem_alloc_zeroed(std::size_t count, std::size_t size) { return std::calloc(count, size); }
inline void* mem_resize(void* block, std::size_t bytes) { return std::realloc(block, bytes); }
inline void mem_release(void* block) { std::free(block); }

}  // namespace rt
}  // namespace aiml
