// fetch_runtime.h: declarations of the runtime functions that fetch_runtime.cpp defines.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of fetch_runtime.cpp that compiled AIML code calls by name. */
int32_t aiml_fetch_status(void);
char* aiml_fetch_text(const char* url);
char* aiml_fetch(const char* method, const char* url, const char* headers, const char* body);
#ifdef __cplusplus
}
#endif
