#pragma once
#include <pthread.h>
#include <stdint.h>

// Set the active CompilerContext and ExecutionEngine for aiml_exec_code.
// Called from jitRun() before/after engine->runFunction().
extern "C" void aiml_set_active_context(void* ctx, void* ee);

// pthread_create for JIT-compiled code: the new thread belongs to the same program as
// its creator, so that `sys.exec` in it sees the isolated program and not the host.
extern "C" int aiml_jit_thread_create(pthread_t* tid, const pthread_attr_t* attr,
                                      void* (*entry)(void*), void* arg);

// Execute a Code object (produced by sys.bundle).
// Returns: 0=success, -1=error, -2=no active context/engine
extern "C" int32_t aiml_exec_code(void* raw);

// Fptable lookup and update — also usable from future libaiml.
// aiml_fptable_find: returns index of named function in fptable (-1 = not found)
// aiml_fptable_update: writes fn_ptr into fptable[func_idx][version-1] and
//                      atomically updates fptable_current[func_idx]
extern "C" int32_t  aiml_fptable_find(const char* name);
extern "C" void aiml_fptable_update(int32_t func_idx, int32_t version, void* fn_ptr);

// Execute a Code object in a fully isolated LLVM context (new_context == 1).
// Saves and restores the caller's active context/engine around the inner JIT run.
// Returns the exit code of the isolated program.
extern "C" int32_t aiml_isolated_exec(void* raw);

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of exec_impl.cpp that compiled AIML code calls by name. */
int32_t aiml_lib_load(void* raw);
int32_t aiml_lib_count(void);
int32_t aiml_exec_code_policy(void* raw, int32_t clearance, int32_t create_level, int32_t replace_level);
#ifdef __cplusplus
}
#endif

