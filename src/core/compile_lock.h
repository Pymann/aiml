// spec/62 F62-99 — one compilation at a time per process.
//
// A running program may compile from several threads at once (`sys.exec` of an isolated
// bundle, `ctx`, `sys.lib_load`, hot reload).  The compiler shares tables between its
// instances: the import cache and its hashes, the defines, the asset store, LLVM's
// one-time initialisation.  Every entry into AIMLCompiler takes this lock; it is
// recursive, because one entry calls another.  It is NEVER held while compiled code runs:
// that code may compile itself or wait for a thread that does.
#pragma once
#include <mutex>

namespace aiml {

// Never destroyed: compilers may still die during static destruction.
inline std::recursive_mutex*& compileMutexSlot() {
    static auto* mu = new std::recursive_mutex();
    return mu;
}

inline std::recursive_mutex& compileMutex() { return *compileMutexSlot(); }

// In a forked child (import_jobs.h): the lock is held by the parent's thread, whose id
// this process does not have, so nobody here could ever take or release it.  The child
// has one thread and gets a lock of its own.
inline void renewCompileMutexInChild() { compileMutexSlot() = new std::recursive_mutex(); }

using CompileLock = std::unique_lock<std::recursive_mutex>;

}  // namespace aiml
