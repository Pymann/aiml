// lock — a mutex behind one pointer (spec/26 §3).
//
// A `lock` variable starts as null.  `init` gives it its mutex; without `init`
// the first `acquire` does.  Until 2026-12-27 `acquire` handed the null pointer
// to pthread_mutex_lock: a forgotten `init` was a SIGSEGV on the first request,
// with nothing said by the compiler.

#include "lock_runtime.h"
#include "checked_alloc.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include <pthread.h>

namespace {
pthread_mutex_t* new_mutex() {
    auto* const mutex = static_cast<pthread_mutex_t*>(aiml_xmalloc(sizeof(pthread_mutex_t)));
    static_cast<void>(pthread_mutex_init(mutex, nullptr));
    return mutex;
}

// The mutex of the slot.  Several threads may arrive at the empty slot at the
// same time: one of them wins, the others drop theirs and take the winner's.
pthread_mutex_t* mutex_of(void** slot) {
    void* known = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (known == nullptr) {
        pthread_mutex_t* const fresh = new_mutex();
        if (__atomic_compare_exchange_n(slot, &known, static_cast<void*>(fresh), false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            known = fresh;
        } else {
            static_cast<void>(pthread_mutex_destroy(fresh));
            aiml::rt::mem_release(fresh);
        }
    }
    return static_cast<pthread_mutex_t*>(known);
}
}  // namespace

// Always a fresh mutex: `init` is the one call that may meet memory nobody has
// cleared, so it must not trust what the slot holds.
extern "C" void aiml_lock_init(void** slot) {
    __atomic_store_n(slot, static_cast<void*>(new_mutex()), __ATOMIC_RELEASE);
}

extern "C" void aiml_lock_acquire(void** slot) {
    static_cast<void>(pthread_mutex_lock(mutex_of(slot)));
}

// A slot without a mutex was never acquired: nothing to release.
extern "C" void aiml_lock_release(void** slot) {
    void* const known = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (known != nullptr) { static_cast<void>(pthread_mutex_unlock(static_cast<pthread_mutex_t*>(known))); }
}
