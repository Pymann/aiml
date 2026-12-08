// clearance_runtime.h: declarations of the runtime functions that clearance_runtime.cpp defines.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of clearance_runtime.cpp that compiled AIML code calls by name. */
int32_t aiml_clearance_export(const char* name, void* fn, int32_t level);
int32_t aiml_clearance_level(void);
int32_t aiml_clearance_create_level(void);
int32_t aiml_clearance_replace_level(void);
#ifdef __cplusplus
}
#endif
