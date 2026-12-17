#include "src/sys/db_tx_runtime.h"

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <iostream>

// Runtime string allocator stub: the compiler's managed string ownership is
// separately exercised by tests/test_db_tx_gateway.aiml.
extern "C" char* aiml_str_dup(const char* value) { return ::strdup(value); }

int main(int argc, char** argv) {
    assert(argc == 2);
    const int64_t domain = aiml_db_tx_open(argv[1]);
    assert(domain > 0 && aiml_db_tx_open(argv[1]) == 0);
    const int64_t first = aiml_db_tx_begin(domain);
    const int64_t second = aiml_db_tx_begin(domain);
    assert(first > 0 && second > first);
    assert(aiml_db_tx_set(first, "inventory", "ore", "3") == 0);
    assert(aiml_db_tx_set(first, "rewards", "empty", "") == 0);
    assert(aiml_db_tx_has(first, "rewards", "empty") == 1);
    assert(aiml_db_tx_has(second, "inventory", "ore") == 0);
    char* value = aiml_db_tx_get(first, "inventory", "ore");
    assert(value != nullptr && std::strcmp(value, "3") == 0);
    std::free(value);
    assert(aiml_db_tx_commit(first) == 0);
    assert(aiml_db_tx_commit(first) == -1);
    assert(aiml_db_tx_commit(second) == -2);
    const int64_t stale = aiml_db_tx_begin(domain);
    assert(aiml_db_tx_checkpoint(domain)==0 && aiml_db_tx_commit(stale)==-2);
    const int64_t abandoned = aiml_db_tx_begin(domain);
    assert(aiml_db_tx_set(abandoned, "inventory", "ore", "discard") == 0);
    assert(aiml_db_tx_close(domain) == 0);
    assert(aiml_db_tx_commit(abandoned) == -1);
    const int64_t reopened = aiml_db_tx_open(argv[1]);
    assert(reopened > abandoned);
    const int64_t read = aiml_db_tx_begin(reopened);
    value = aiml_db_tx_get(read, "inventory", "ore");
    assert(value != nullptr && std::strcmp(value, "3") == 0);
    std::free(value);
    assert(aiml_db_tx_has(read, "rewards", "empty") == 1);
    assert(aiml_db_tx_has(read, "rewards", "missing") == 0);
    assert(aiml_db_tx_delete(read, "inventory", "ore") == 0);
    assert(aiml_db_tx_has(read, "inventory", "ore") == 0);
    assert(aiml_db_tx_rollback(read) == 0);
    const auto reserve_a = aiml_db_tx_begin(reopened);
    const auto reserve_b = aiml_db_tx_begin(reopened);
    assert(aiml_db_tx_insert_if_absent(reserve_a, "quests", "unique", "") == 1);
    assert(aiml_db_tx_insert_if_absent(reserve_a, "quests", "unique", "no") == 0);
    assert(aiml_db_tx_insert_if_absent(reserve_b, "quests", "unique", "rival") == 1);
    assert(aiml_db_tx_compare_exchange(reserve_a, "quests", "absent", "", "no") == 0);
    assert(aiml_db_tx_compare_exchange(reserve_a, "quests", "unique", "wrong", "no") == 0);
    assert(aiml_db_tx_compare_exchange(reserve_a, "quests", "unique", "", "owner") == 1);
    assert(aiml_db_tx_commit(reserve_a) == 0 && aiml_db_tx_commit(reserve_b) == -2);
    const auto change = aiml_db_tx_begin(reopened);
    assert(aiml_db_tx_compare_exchange(change, "quests", "unique", "owner", "discard") == 1);
    assert(aiml_db_tx_rollback(change) == 0);
    assert(aiml_db_tx_insert_if_absent(0, "quests", "unique", "no") == -1);
    assert(aiml_db_tx_close(reopened) == 0);
    const auto again = aiml_db_tx_open(argv[1]);
    const auto verify = aiml_db_tx_begin(again);
    value = aiml_db_tx_get(verify, "quests", "unique");
    assert(value != nullptr && std::strcmp(value, "owner") == 0);
    std::free(value);
    assert(aiml_db_tx_compare_exchange(verify, "quests", "unique", "owner", nullptr) == -5);
    assert(aiml_db_tx_close(again) == 0);
    assert(aiml_db_tx_begin(domain) == 0);
    assert(aiml_db_tx_set(0, "inventory", "ore", "x") == -1);
    std::cout << "PASS AIML transaction C ABI: tokens, status, copies, close, reopen\n";
}
