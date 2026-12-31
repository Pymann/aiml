#ifndef AIML_DB_WEB_H
#define AIML_DB_WEB_H
/*
 * db_web.h — durable backing of a persistent Kv in the browser (spec/31 §6.11).
 *
 * Natively a persistent Kv is a WAL file mapped with MAP_SHARED: the kernel writes
 * the dirty pages back.  Emscripten's mmap is a private copy, nothing would ever
 * reach a durable place.  In the browser the same records therefore live in
 * IndexedDB, one entry per key; db_runtime.cpp keeps its WAL image in the wasm
 * heap and reports every change here.
 *
 * Only compiled for Emscripten.
 */
#ifdef __EMSCRIPTEN__
#include <cstdint>

/* Opens the database if needed and reads all records of `store`.  Suspends the
 * program (Asyncify).  Returns a malloc'd block the caller releases, or null if the
 * browser has no usable IndexedDB (the reason is in aiml_db_web_error):
 *   u32 count, then per record  u32 key_len, u32 val_len, u8 blob, key, val     */
uint8_t* aiml_db_web_load(const char* store);

/* Queue a change.  Changes made without giving control back to the browser end up
 * in ONE IndexedDB transaction, across stores: all of them or none. */
void aiml_db_web_put(const char* store, const char* key, uint32_t key_len,
                     const void* val, uint32_t val_len, bool blob);
void aiml_db_web_del(const char* store, const char* key, uint32_t key_len);
void aiml_db_web_clear(const char* store);

/* Waits until everything queued is durable.  Suspends the program (Asyncify).
 * 0 = durable, -1 = the browser refused (the changes stay queued). */
int32_t aiml_db_web_flush();

/* Text of the last failed write or open, "" if the last one succeeded.  malloc'd. */
char* aiml_db_web_error();
#endif
#endif
