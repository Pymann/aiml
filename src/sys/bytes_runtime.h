// bytes_runtime.h: declarations of the runtime functions that bytes_runtime.cpp defines.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of bytes_runtime.cpp that compiled AIML code calls by name. */
void* aiml_bytes_slice(const uint8_t* data, int32_t size, int64_t off, int64_t n);
void* aiml_bytes_concat(const uint8_t* a, int32_t alen, const uint8_t* b, int32_t blen);
int32_t aiml_bytes_u8(const uint8_t* data, int32_t size, int64_t idx);
int64_t aiml_bytes_find(const uint8_t* data, int32_t size, int32_t byte, int64_t from);
int64_t aiml_bytes_be32(const uint8_t* data, int32_t size, int64_t off);
void* aiml_bytes_from_be32(int64_t v);
void* aiml_bytes_from_u8(int32_t v);
char* aiml_bytes_to_hex(const uint8_t* data, int32_t size, int64_t off, int64_t n);
void* aiml_bytes_from_hex(const char* s);
void* aiml_bytes_from_string(const char* s);
char* aiml_bytes_text(const uint8_t* data, int32_t size, int64_t off, int64_t n);
void* aiml_bytes_read_file(const char* path);
void* aiml_bytes_zlib(const uint8_t* data, int32_t size, int32_t level);
void* aiml_bytes_zlib_at(const uint8_t* data, int32_t size, int64_t off);
int64_t aiml_bytes_zlib_consumed(void);
int64_t aiml_bytes_crc32(const uint8_t* data, int32_t size, int64_t off, int64_t n);
int32_t aiml_bytes_compare(const uint8_t* a, int32_t alen, int64_t aoff, const uint8_t* b, int32_t blen, int64_t boff, int64_t n);
void* aiml_bytes_delta_apply(const uint8_t* base, int32_t base_len, const uint8_t* delta, int32_t delta_len);
int64_t aiml_fsmeta_stat(const char* p, int32_t field);
int32_t aiml_fsmeta_chmod(const char* p, int64_t mode);
int32_t aiml_fsmeta_chown(const char* p, int64_t uid, int64_t gid);
int32_t aiml_fsmeta_mknod(const char* p, int64_t mode, int64_t maj, int64_t min);
int32_t aiml_fsmeta_set_mtime(const char* p, int64_t sec, int64_t nsec);
char* aiml_fsmeta_xattrs(const char* p);
void* aiml_fsmeta_xattr_get(const char* p, const char* name);
int32_t aiml_fsmeta_xattr_set(const char* p, const char* name, const uint8_t* data, int32_t len);
int64_t aiml_bytes_append_file(const char* path, const uint8_t* data, int32_t len);
void* aiml_bytes_file_slice(const char* path, int64_t off, int64_t len);
int64_t aiml_bytes_copy_range(const char* src, int64_t off, int64_t len, const char* dst);
int64_t aiml_bytes_gzip_file(const char* src, const char* dst, int32_t level);
int64_t aiml_bytes_gunzip_file(const char* src, const char* dst);
#ifdef __cplusplus
}
#endif
