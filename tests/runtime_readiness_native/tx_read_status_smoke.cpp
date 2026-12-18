// Read-status matrix for the transaction gateway (spec/31 §5.1.3).
//
// tx_get alone cannot tell a present empty value, a missing key and an error
// apart — all read as "". tx_has is the oracle that must keep them distinct:
// 1 present, 0 missing, -2 conflict, -1 closed. This pins that contract so a
// future change cannot quietly collapse the codes and strand callers that rely
// on tx_has for control flow.
#include "src/sys/db_tx_runtime.h"

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

extern "C" char* aiml_str_dup(const char* value) { return ::strdup(value); }

namespace {
// get() must always be "" here (empty value / missing / error), proving that
// branching on get() alone is impossible and that has() is the only oracle.
std::string read_get(int64_t session, const char* store, const char* key) {
    char* const raw = aiml_db_tx_get(session, store, key);
    const std::string value = raw != nullptr ? raw : "<null>";
    std::free(raw);
    return value;
}
}  // namespace

int main(int argc, char** argv) {
    assert(argc == 2);
    const int64_t domain = aiml_db_tx_open(argv[1]);
    assert(domain > 0);

    const int64_t writer = aiml_db_tx_begin(domain);
    assert(aiml_db_tx_set(writer, "store", "empty", "") == 0);

    // Present but empty: has distinguishes it from missing; get cannot.
    assert(aiml_db_tx_has(writer, "store", "empty") == 1);
    assert(read_get(writer, "store", "empty").empty());

    // Missing key.
    assert(aiml_db_tx_has(writer, "store", "absent") == 0);
    assert(read_get(writer, "store", "absent").empty());

    assert(aiml_db_tx_commit(writer) == 0);

    // Conflict: a second committed session poisons this one; has reports -2, get "".
    const int64_t loser = aiml_db_tx_begin(domain);
    const int64_t winner = aiml_db_tx_begin(domain);
    assert(aiml_db_tx_set(winner, "store", "k", "v") == 0 && aiml_db_tx_commit(winner) == 0);
    assert(aiml_db_tx_has(loser, "store", "empty") == -2);
    assert(read_get(loser, "store", "empty").empty());
    assert(aiml_db_tx_rollback(loser) == 0);

    // Closed / invalid token: has reports -1, get "".
    const int64_t reader = aiml_db_tx_begin(domain);
    assert(aiml_db_tx_close(domain) == 0);
    assert(aiml_db_tx_has(reader, "store", "empty") == -1);
    assert(read_get(reader, "store", "empty").empty());

    std::cout << "PASS tx read-status matrix: present-empty/missing/conflict/closed distinct via has\n";
}
