/*
 * checked_alloc.h — allocation for the runtime that never hands back nullptr.
 *
 * The runtime stores into a fresh allocation right away (`p->field = ...`,
 * `memcpy(p, ...)`).  Out of memory used to make that a write through a null
 * pointer; with these helpers the process ends with a message instead.  Use them
 * where the caller has no way to report the failure; code that can report it
 * (returns nullptr / an empty result) keeps testing the plain calls itself.
 */
#pragma once

#include <cstddef>
#include "rt_libc.h"  // C library access goes through aiml::rt
#include <cstdio>
#include <cstdlib>

[[noreturn]] inline void aiml_alloc_failed(std::size_t bytes) {
    aiml::rt::file_print(stderr, "[aiml] FATAL: out of memory (%zu bytes)\n", bytes);
    std::abort();
}

/* malloc(0) may return nullptr; one byte keeps "nullptr means failure". */
inline void* aiml_xmalloc(std::size_t bytes) {
    void* const p = aiml::rt::mem_alloc(bytes != 0 ? bytes : 1);
    if (p == nullptr) { aiml_alloc_failed(bytes); }
    return p;
}

inline void* aiml_xcalloc(std::size_t count, std::size_t size) {
    void* const p = aiml::rt::mem_alloc_zeroed(count != 0 ? count : 1, size != 0 ? size : 1);
    if (p == nullptr) { aiml_alloc_failed(count * size); }
    return p;
}

inline void* aiml_xrealloc(void* old, std::size_t bytes) {
    void* const p = aiml::rt::mem_resize(old, bytes != 0 ? bytes : 1);
    if (p == nullptr) { aiml_alloc_failed(bytes); }
    return p;
}
