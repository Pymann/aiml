#pragma once
// Stub for the gradient-check driver: tensor_runtime.cpp includes <openssl/evp.h>
// for tensor.sha256 only, which the driver never calls.  Every call fails.
#define EVP_MAX_MD_SIZE 64
struct evp_md_ctx_st;
typedef struct evp_md_ctx_st EVP_MD_CTX;
struct evp_md_st;
typedef struct evp_md_st EVP_MD;
struct engine_st;
typedef struct engine_st ENGINE;
inline EVP_MD_CTX* EVP_MD_CTX_new(void) { return nullptr; }
inline void EVP_MD_CTX_free(EVP_MD_CTX*) {}
inline const EVP_MD* EVP_sha256(void) { return nullptr; }
inline int EVP_DigestInit_ex(EVP_MD_CTX*, const EVP_MD*, ENGINE*) { return 0; }
inline int EVP_DigestUpdate(EVP_MD_CTX*, const void*, unsigned long) { return 0; }
inline int EVP_DigestFinal_ex(EVP_MD_CTX*, unsigned char*, unsigned int*) { return 0; }
