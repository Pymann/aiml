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
/* Non-blocking fetch (spec/32_2 F32-2-67…F32-2-73): a job number, polled by the frame loop. */
int32_t aiml_fetch_start(const char* method, const char* url, const char* headers, const char* body);
int32_t aiml_fetch_poll(int32_t id);
int32_t aiml_fetch_status_of(int32_t id);
char* aiml_fetch_result(int32_t id);
char* aiml_fetch_header_of(int32_t id, const char* name);
void aiml_fetch_free(int32_t id);
#ifdef __cplusplus
}
#endif
