// ssh_runtime.h: declarations of the runtime functions that ssh_runtime.cpp defines.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of ssh_runtime.cpp that compiled AIML code calls by name. */
void* aiml_ssh_connect(const char* host, int32_t port, const char* user, int32_t timeout_ms);
const char* aiml_ssh_fingerprint(void* s);
int32_t aiml_ssh_accept_host(void* s, const char* expected);
int32_t aiml_ssh_auth_password(void* s, const char* pw);
int32_t aiml_ssh_auth_pubkey_auto(void* s);
void* aiml_ssh_exec(void* s, const char* cmd);
int32_t aiml_ssh_ch_write(void* c, const char* text);
int32_t aiml_ssh_ch_write_buffer(void* c, void* data, int32_t len);
int32_t aiml_ssh_ch_send_eof(void* c);
const char* aiml_ssh_ch_read_out(void* c, int32_t max_bytes);
const char* aiml_ssh_ch_read_err(void* c, int32_t max_bytes);
int32_t aiml_ssh_ch_is_eof(void* c);
int32_t aiml_ssh_ch_exit_code(void* c);
void aiml_ssh_ch_close(void* c);
void aiml_ssh_close(void* s);
const char* aiml_ssh_last_error(void* s);
void* aiml_ssh_test_listen(int32_t port, const char* user, const char* pass);
const char* aiml_ssh_test_fingerprint(void* s);
void* aiml_ssh_test_serve_async(void* s);
void aiml_ssh_test_stop(void* s);
#ifdef __cplusplus
}
#endif
