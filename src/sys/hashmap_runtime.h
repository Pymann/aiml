// hashmap_runtime.h: declarations of the runtime functions that hashmap_runtime.cpp defines.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of hashmap_runtime.cpp that compiled AIML code calls by name. */
void* aiml_hashmap_new(int32_t key_kind, int32_t val_kind);
void aiml_hashmap_retain(void* h);
void aiml_hashmap_release(void* h);
void* aiml_hashmap_clone(void* h);
void aiml_hashmap_put_bits(void* h, const char* sk, int64_t ik, uint64_t bits);
void aiml_hashmap_put_str(void* h, const char* sk, int64_t ik, const char* value);
uint64_t aiml_hashmap_get_bits(void* h, const char* sk, int64_t ik);
const char* aiml_hashmap_get_str(void* h, const char* sk, int64_t ik);
int64_t aiml_hashmap_add(void* h, const char* sk, int64_t ik, int64_t delta);
int32_t aiml_hashmap_contains(void* h, const char* sk, int64_t ik);
int32_t aiml_hashmap_remove(void* h, const char* sk, int64_t ik);
int32_t aiml_hashmap_len(void* h);
void aiml_hashmap_clear(void* h);
int32_t aiml_hashmap_keys_fill(void* h, void* list_ptr, int32_t elem_size);
#ifdef __cplusplus
}
#endif
