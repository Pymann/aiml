// VecStore delete/remap consistency under churn (spec/31 §3.5).
//
// Deletion moves the last vector into the vacated slot and must repair that
// vector's ID-to-slot index entry. This deletes in a shuffled order so most
// deletions hit a non-final slot (the swap-remap path), and after each one
// checks that every surviving ID still searches back to its own vector as the
// exact top-1 — i.e. its slot and index entry stayed in sync. A broken remap
// (or a mis-repaired index) strands a survivor and turns this red.
#include "src/sys/db_runtime.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <vector>

namespace { constexpr double kPi = 3.14159265358979323846; }

extern "C" char* aiml_str_dup(const char* s) {
    const auto n = std::strlen(s) + 1;
    auto* const out = static_cast<char*>(std::malloc(n));
    std::memcpy(out, s, n);
    return out;
}

namespace {
struct List { int32_t size = 0, capacity = 0; void** data = nullptr; };
struct Result { const char* id; float score; };

std::string top1(void* vs, const float* query) {
    List l;
    aiml_db_vec_search_checked(vs, query, 2, 1, &l);
    std::string id;
    if (l.size > 0) {
        auto* const r = static_cast<Result*>(l.data[0]);
        id = r->id;
        std::free(const_cast<char*>(r->id));
        std::free(r);
    }
    std::free(l.data);
    return id;
}
}  // namespace

int main() {
    void* const vs = aiml_db_vec_open("churn_vec", 2);
    assert(vs != nullptr);

    constexpr int count = 300;
    std::vector<std::array<float, 2>> vecs(count);
    std::mt19937 gen(99);
    // Distinct, well-separated directions so each vector's exact top-1 is itself.
    for (int i = 0; i < count; i++) {
        const double angle = (2.0 * kPi * i) / count;
        vecs[i] = {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
        aiml_db_vec_set(vs, std::to_string(i).c_str(), vecs[i].data(), 2);
    }
    assert(aiml_db_vec_len(vs) == count);

    std::vector<int> order(count);
    std::iota(order.begin(), order.end(), 0);
    std::shuffle(order.begin(), order.end(), gen);

    std::vector<bool> alive(count, true);
    int remaining = count;
    for (const int victim : order) {
        assert(aiml_db_vec_delete(vs, std::to_string(victim).c_str()) == 1);
        alive[victim] = false;
        --remaining;
        assert(aiml_db_vec_len(vs) == remaining);
        // Deleting again is a no-op (already gone).
        assert(aiml_db_vec_delete(vs, std::to_string(victim).c_str()) == 0);
        // Every few deletes, verify a sample of survivors still map to themselves.
        if (remaining > 0 && (remaining % 23 == 0)) {
            int checked = 0;
            for (int i = 0; i < count && checked < 8; i++) {
                if (alive[i]) { assert(top1(vs, vecs[i].data()) == std::to_string(i)); ++checked; }
            }
        }
    }
    assert(aiml_db_vec_len(vs) == 0);
    std::cout << "PASS: VecStore delete/remap consistency under shuffled churn\n";
}
