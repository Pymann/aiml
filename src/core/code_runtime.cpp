// code_runtime.cpp — C runtime support for __aiml_code_t
// Called from LLVM IR via ctx.getFunction("aiml_code_*").
// Exported with C linkage so JIT can find them via -rdynamic.
//
// Struct layouts (must match LLVM IR exactly):
//
//   GenericList: { int32_t size, int32_t capacity, void* data }
//     → matches ListImpl::getListStructType() = { i32, i32, ptr }
//     → on x86-64: offsets 0, 4, 8 (total 16 bytes)
//
//   __aiml_code_t: { char* id, char* start_call, void* code_chunks, void* data_chunks, int8_t new_context }
//     → matches code_impl.cpp getStructType() = { i8*, i8*, i8*, i8*, i8 }
//     → on x86-64: offsets 0, 8, 16, 24, 32 (sizeof = 40 with 7 bytes padding)

#include "code_runtime.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include <string>
#include <set>
#include <mutex>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include "../sys/string_runtime.h"
#include "../sys/checked_alloc.h"

// ── Internal struct mirrors ───────────────────────────────────────────────────

namespace {
struct AimlList {
    int32_t size;
    int32_t capacity;
    char**  data;   // for list<string>: array of char*
};

struct AimlCode {
    char*     id;
    char*     start_call;
    AimlList* code_chunks;
    AimlList* data_chunks;
    int8_t    new_context;  // 0 = shared context (default), 1 = isolated context
};

// ── Internal helpers ──────────────────────────────────────────────────────────

static AimlList* aiml_list_new(int32_t capacity) {
    AimlList* const l = static_cast<AimlList*>(aiml_xmalloc(sizeof(AimlList)));
    l->size = 0;
    l->capacity = capacity < 4 ? 4 : capacity;
    l->data = static_cast<char**>(aiml::rt::mem_alloc(sizeof(char*) * l->capacity));
    return l;
}

static void aiml_list_push_borrow(AimlList* l, char* s) {
    if (l->size >= l->capacity) {
        l->capacity *= 2;
        l->data = static_cast<char**>(aiml::rt::mem_resize(l->data, sizeof(char*) * l->capacity));
    }
    l->data[l->size] = s; ++l->size;  // borrowed pointer; caller keeps ownership
}
}  // namespace

// ── Public C API ──────────────────────────────────────────────────────────────
extern "C" {

// aiml_code_id(void* code) -> const char* (FNV-1a of the code_chunks)
// spec/62 F62-85: the content address of a bundle is the part of the
// step key that captures the BODY — for composed
// pipelines it takes the place of the source text hash.
const char* aiml_code_id(void* raw) {
    const char* ret_val = "";
    if (raw != nullptr) {
        AimlCode* const c = static_cast<AimlCode*>(raw);
        ret_val = c->id != nullptr ? c->id : "";
    }
    return ret_val;
}

// aiml_code_contains(void* code, const char* needle) -> int (1/0)
// Searches code_chunks for needle.
int32_t aiml_code_contains(void* raw, const char* needle) {
    if (raw == nullptr || needle == nullptr) { return 0; }
    AimlCode* const c = static_cast<AimlCode*>(raw);
    AimlList* const cc = c->code_chunks;
    if (cc != nullptr) {
        for (int32_t i = 0; i < cc->size; i++) {
            if (cc->data[i] != nullptr && aiml::rt::str_find(cc->data[i], needle) != nullptr) { return 1; }
        }
    }
    return 0;
}

/* spec/62 F62-102/F62-103: which bundles were checked with `pure: true`.
 * A side set instead of a field in the struct, because the struct layout must
 * match the LLVM IR exactly (see the head of this file) — an
 * additional field would be an ABI change for a mere note. */
static std::set<std::string>& pure_ids() {
    static std::set<std::string> ids;
    return ids;
}
static std::mutex& pure_mu() {
    static std::mutex mu;
    return mu;
}

extern "C" void aiml_code_mark_pure(const char* id) {
    if (id == nullptr) { return; }
    std::lock_guard<std::mutex> g(pure_mu());
    pure_ids().insert(id);
}

extern "C" int32_t aiml_code_is_pure(void* raw) {
    if (raw == nullptr) { return 0; }
    AimlCode* const c = static_cast<AimlCode*>(raw);
    if (c->id == nullptr) { return 0; }
    std::lock_guard<std::mutex> g(pure_mu());
    return pure_ids().count(c->id) != 0 ? 1 : 0;
}

// aiml_code_tostring(void* code) -> char* (refcounted; caller eventually
// releases via aiml_str_decref).  Returns code_chunks + data_chunks
// concatenated with '\n' separator.
// Assemble chunks as a YAML SEQUENCE, not as a text chain.
//
// Every chunk is a top-level mapping (`def:` ...).  If you glue two
// of them together, you get ONE mapping with the key `def:` twice —
// when read back only the last one survives, and the receiver reports
// `Unknown function` for everything else.  Noticed when the transitive
// collection (spec/29_2 §16) made bundles with more than one chunk normal:
// the socket test sent run_pipeline + lib_greet and lost run_pipeline.
// An aiml program IS a sequence, so the sequence is also the right
// serialisation (spec/29_2 §21).  exec_chunks_to_yaml does the same.
static std::string chunks_as_sequence(const AimlList* lst) {
    std::string out;
    std::string ret_val{};
    if (lst == nullptr) {
        ret_val = std::move(out);
    } else {
        for (int32_t i = 0; i < lst->size; i++) {
            const char* const raw = lst->data[i];
            if (raw == nullptr || *raw == 0) { continue; }
            std::string chunk(raw);
            while (!chunk.empty() && (chunk.back() == '\n' || chunk.back() == '\r')) { chunk.pop_back(); }
            if (chunk.empty()) { continue; }
            const size_t head = chunk.find_first_not_of(" \t");
            // Already a sequence element (e.g. a whole program from code_from)?
            // Then take it over unchanged, otherwise there would be a sequence inside
            // a sequence.
            if (head != std::string::npos && chunk.compare(head, 2, "- ") == 0) {
                out += chunk;
                out += "\n";
                continue;
            }
            out += "- ";
            for (char ch : chunk) {
                out += ch;
                if (ch == '\n') { out += "  "; }
            }
            out += "\n";
        }
        ret_val = std::move(out);
    }
    return ret_val;
}

char* aiml_code_tostring(void* raw) {
    if (raw == nullptr) { return aiml_str_alloc(0); }
    AimlCode* const c = static_cast<AimlCode*>(raw);
    std::string code_seq = chunks_as_sequence(c->code_chunks);
    std::string data_seq = chunks_as_sequence(c->data_chunks);
    char* const code_str = aiml_str_alloc(code_seq.size());
    aiml::rt::mem_copy(code_str, code_seq.data(), code_seq.size());
    char* const data_str = aiml_str_alloc(data_seq.size());
    aiml::rt::mem_copy(data_str, data_seq.data(), data_seq.size());

    const bool code_empty = (code_str[0] == '\0');
    const bool data_empty = (data_str[0] == '\0');

    if (code_empty && data_empty) { aiml_str_decref(data_str); return code_str; }
    if (data_empty)               { aiml_str_decref(data_str); return code_str; }
    if (code_empty)               { aiml_str_decref(code_str); return data_str; }

    const size_t clen = aiml::rt::str_length(code_str);
    const size_t dlen = aiml::rt::str_length(data_str);
    char* const result = aiml_str_alloc(clen + dlen);
    aiml::rt::mem_copy(result, code_str, clen);
    aiml::rt::mem_copy(&result[clen], data_str, dlen);
    aiml_str_decref(code_str);
    aiml_str_decref(data_str);
    return result;
}

// aiml_code_merge(void* a, void* b) -> void* (new heap-allocated AimlCode)
// Merges code_chunks and data_chunks; start_call inherited from a.
void* aiml_code_merge(void* a_raw, void* b_raw) {
    void* ret_val{};
    if (a_raw == nullptr) {
        ret_val = b_raw;
    } else {
        if (b_raw == nullptr) {
            ret_val = a_raw;
        } else {
            AimlCode* const a = static_cast<AimlCode*>(a_raw);
            AimlCode* const b = static_cast<AimlCode*>(b_raw);

            const int32_t ca = (a->code_chunks != nullptr) ? a->code_chunks->size : 0;
            const int32_t cb = (b->code_chunks != nullptr) ? b->code_chunks->size : 0;
            AimlList* const cc = aiml_list_new(ca + cb + 1);
            if (a->code_chunks != nullptr) { for (int32_t i = 0; i < a->code_chunks->size; i++) { aiml_list_push_borrow(cc, a->code_chunks->data[i]); } }
            if (b->code_chunks != nullptr) { for (int32_t i = 0; i < b->code_chunks->size; i++) { aiml_list_push_borrow(cc, b->code_chunks->data[i]); } }

            const int32_t da = (a->data_chunks != nullptr) ? a->data_chunks->size : 0;
            const int32_t db = (b->data_chunks != nullptr) ? b->data_chunks->size : 0;
            AimlList* const dc = aiml_list_new(da + db + 1);
            if (a->data_chunks != nullptr) { for (int32_t i = 0; i < a->data_chunks->size; i++) { aiml_list_push_borrow(dc, a->data_chunks->data[i]); } }
            if (b->data_chunks != nullptr) { for (int32_t i = 0; i < b->data_chunks->size; i++) { aiml_list_push_borrow(dc, b->data_chunks->data[i]); } }

            AimlCode* const result = static_cast<AimlCode*>(aiml_xmalloc(sizeof(AimlCode)));
            result->id          = a->id;
            result->start_call  = a->start_call;
            result->code_chunks = cc;
            result->data_chunks = dc;
            /* new_context used to stay UNinitialised here — malloc garbage in a
             * field that decides isolated-vs-shared.  Inherit from the first operand,
             * as start_call does too. */
            result->new_context = a->new_context;
            ret_val = result;
        }
    }
    return ret_val;
}

/* aiml_code_from_string — counterpart to aiml_code_tostring (spec/29_2 §13).
 * Builds a code object again from aiml source text, so that a bundle can travel over a
 * connection: the sender serialises with toString, the receiver
 * restores it here and runs it with sys.exec.
 *   start    — function name that is called after compiling ("" = none)
 *   new_ctx  — 1 = isolated context (the only thing that works in an AOT binary) */
void* aiml_code_from_string(const char* src, const char* start, int8_t new_ctx) {
    void* ret_val = nullptr;
    if (src != nullptr) {
        AimlList* const cc = aiml_list_new(1);
        aiml_list_push_borrow(cc, aiml_str_dup(src));
        AimlList* const dc = aiml_list_new(1);

        AimlCode* const c    = static_cast<AimlCode*>(aiml_xmalloc(sizeof(AimlCode)));
        c->id          = aiml_str_dup("from_string");
        if (start != nullptr && start[0] != '\0') {
            std::string sc = std::string("{\"call\":[\"") + start + "\"]}";
            c->start_call = aiml_str_dup(sc.c_str());
        } else {
            c->start_call = aiml_str_dup("");
        }
        c->code_chunks = cc;
        c->data_chunks = dc;
        c->new_context = new_ctx;
        ret_val = c;
    }
    return ret_val;
}

} // extern "C"
