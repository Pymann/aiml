#pragma once
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

// Opt-in journal-managed text KV domain (spec/31 §5.1.3).
// IDs are process-local opaque tokens, never native pointers.
int64_t aiml_db_tx_open(const char* root);
int32_t aiml_db_tx_close(int64_t domain);
int32_t aiml_db_tx_checkpoint(int64_t domain);
int64_t aiml_db_tx_begin(int64_t domain);
int32_t aiml_db_tx_set(int64_t session, const char* store, const char* key, const char* text);
int32_t aiml_db_tx_insert_if_absent(int64_t session, const char* store, const char* key, const char* value);
int32_t aiml_db_tx_compare_exchange(int64_t session, const char* store, const char* key, const char* expected, const char* replacement);
int32_t aiml_db_tx_delete(int64_t session, const char* store, const char* key);
int32_t aiml_db_tx_has(int64_t session, const char* store, const char* key);
char* aiml_db_tx_get(int64_t session, const char* store, const char* key);
int32_t aiml_db_tx_commit(int64_t session);
int32_t aiml_db_tx_rollback(int64_t session);

#ifdef __cplusplus
}
#endif
