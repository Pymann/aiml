// netfs_runtime.h: declarations of the runtime functions that netfs_runtime.cpp defines.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of netfs_runtime.cpp that compiled AIML code calls by name. */
int32_t aiml_netfs_cred_from_file(const char* path);
int32_t aiml_netfs_connect(const char* url, int32_t cred);
char* aiml_netfs_last_error(void);
char* aiml_netfs_list(const char* rel);
char* aiml_netfs_read_file(const char* rel);
int32_t aiml_netfs_write_file(const char* rel, const char* data);
void aiml_netfs_close(void);
int32_t aiml_netfs_available(void);
#ifdef __cplusplus
}
#endif
