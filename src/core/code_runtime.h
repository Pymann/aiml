// code_runtime.h: declarations of the runtime functions that code_runtime.cpp defines.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of code_runtime.cpp that compiled AIML code calls by name. */
const char* aiml_code_id(void* raw);
int32_t aiml_code_contains(void* raw, const char* needle);
void aiml_code_mark_pure(const char* id);
int32_t aiml_code_is_pure(void* raw);
char* aiml_code_tostring(void* raw);
void* aiml_code_merge(void* a_raw, void* b_raw);
void* aiml_code_from_string(const char* src, const char* start, int8_t new_ctx);
#ifdef __cplusplus
}
#endif
