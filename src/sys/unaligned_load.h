/*
 * unaligned_load.h — read a value of type T from a byte address.
 *
 * The runtime keeps pointers and counters inside raw buffers (list slots,
 * map key/value columns, headers in front of a payload).  Reading them through
 * a reinterpret_cast pointer assumes the address is aligned for T; memcpy makes
 * no such assumption and compiles to the same single load.
 */
#pragma once

#include <cstring>
#include "rt_libc.h"  // C library access goes through aiml::rt
#include <type_traits>

namespace aiml {

template <typename T>
inline T load_unaligned(const void* src) {
    static_assert(std::is_trivially_copyable<T>::value, "load_unaligned needs a trivially copyable type");
    T value{};
    aiml::rt::mem_copy(&value, src, sizeof(T));
    return value;
}

}  // namespace aiml
