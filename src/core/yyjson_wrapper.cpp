// yyjson_wrapper.cpp
// C-callable wrapper around yyjson for use from LLVM JIT IR.
// All functions are exported with C linkage so ctx.getFunction() can find them.

#define YYJSON_DISABLE_READER 0
#define YYJSON_DISABLE_WRITER 0
#include <array>
#include "../sys/float_types.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "yyjson_third_party.h"
#include "yyjson_wrapper.h"
#include "../sys/string_runtime.h"
#include <cstddef>
#include <cassert>
#include <string>
#include <vector>
#include "../sys/checked_alloc.h"

// ── Internal types ────────────────────────────────────────────────────────────

// Writer context: stack-based JSON builder
namespace {
struct aiml_jw_t {
    yyjson_mut_doc* doc;
    // Stack of current containers: objects or arrays
    static const int32_t MAX_DEPTH = 64;
    std::array<yyjson_mut_val*, MAX_DEPTH> stack;
    int32_t depth;  // index of current top of stack

    yyjson_mut_val* top() { return stack[depth]; }
};

// Reader context: wraps a yyjson_val* (current object/array being read)
struct aiml_jr_t {
    yyjson_doc* doc;     // non-null only for root; sub-readers borrow parent's doc
    yyjson_val* val;     // current object/array value
    bool owns_doc;
    bool is_content;     // root of a list or map: `val` IS the array / the object of the entries
    bool old_root;       // root whose kind nobody named: a program built before 2026-12-27
    std::string path;    // where this reader is in the document ("" = root) — for errors
};

// ── Helpers ───────────────────────────────────────────────────────────────────

static yyjson_mut_val* jw_cur(const aiml_jw_t* w) { return w->stack[w->depth]; }

static void jw_push(aiml_jw_t* w, yyjson_mut_val* v) {
    assert(w->depth + 1 < aiml_jw_t::MAX_DEPTH);
    ++w->depth; w->stack[w->depth] = v;
}

static void jw_pop(aiml_jw_t* w) {
    assert(w->depth > 0);
    --w->depth;
}

// Add a key-value pair to the current object on the stack
static void jw_add_kv(const aiml_jw_t* w, const char* key, yyjson_mut_val* val) {
    static_cast<void>(yyjson_mut_obj_add(jw_cur(w), yyjson_mut_str(w->doc, key), val));
}

// Append a value to the current array on the stack
static void jw_arr_append(const aiml_jw_t* w, yyjson_mut_val* val) {
    static_cast<void>(yyjson_mut_arr_append(jw_cur(w), val));
}


static char* aiml_strdup_cpp(const std::string& s) {
    // Refcounted alloc — returns to AIML user code (aiml_json_* / aiml_jr_*
    // getters), which manages lifetime via aiml_str_decref on rebind/scope-exit.
    char* const out = aiml_str_alloc(s.size());
    char* ret_val = nullptr;
    if (out != nullptr) {
        aiml::rt::mem_copy(out, s.c_str(), s.size());
        ret_val = out;
    }
    return ret_val;
}

static std::string aiml_pretty_json_cpp(const char* json, const char* indent, const char* newline_str) {
    std::string src = json != nullptr ? json : "";
    std::string indentUnit = (indent != nullptr && *indent != 0) ? indent : "  ";
    std::string newline = (newline_str != nullptr && *newline_str != 0) ? newline_str : "\n";
    std::string out;
    out.reserve(src.size() + src.size() / 2);
    int32_t depth = 0;
    bool inString = false;
    bool escaped = false;

    auto append_indent = [&]() {
        for (int32_t i = 0; i < depth; ++i) { out += indentUnit; }
    };

    for (size_t i = 0; i < src.size(); ++i) {
        const char c = src[i];
        if (inString) {
            out += c;
            if (escaped) { escaped = false; }
            else if (c == '\\') { escaped = true; }
            else if (c == '"') { inString = false; } else {
                // No other case.
            }
            continue;
        }
        switch (c) {
            case '"':
                inString = true;
                out += c;
                break;
            case '{':
            case '[':
                out += c;
                if (i + 1 < src.size() && !((c == '{' && src[i + 1] == '}') || (c == '[' && src[i + 1] == ']'))) {
                    out += newline;
                    ++depth;
                    append_indent();
                }
                break;
            case '}':
            case ']':
                if (!out.empty() && out.size() >= newline.size() && out.compare(out.size() - newline.size(), newline.size(), newline) != 0) {
                    out += newline;
                }
                depth = depth > 0 ? depth - 1 : 0;
                append_indent();
                out += c;
                break;
            case ',':
                out += c;
                out += newline;
                append_indent();
                break;
            case ':':
                out += ": ";
                break;
            case ' ':
            case '\n':
            case '\r':
            case '\t':
                break;
            default:
                out += c;
                break;
        }
    }
    return out;
}
}  // namespace

// ── Write API ─────────────────────────────────────────────────────────────────

extern "C" {

void* aiml_jw_new() {
    auto* const w = static_cast<aiml_jw_t*>(aiml_xmalloc(sizeof(aiml_jw_t)));
    w->doc   = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* const root = yyjson_mut_obj(w->doc);
    yyjson_mut_doc_set_root(w->doc, root);
    w->depth = 0;
    w->stack[0] = root;
    return w;
}

// A document whose root is an array: a list as a value of its own (spec/29 §5.2).
void* aiml_jw_new_arr() {
    auto* const w = static_cast<aiml_jw_t*>(aiml_jw_new());
    yyjson_mut_val* const root = yyjson_mut_arr(w->doc);
    yyjson_mut_doc_set_root(w->doc, root);
    w->stack[0] = root;
    return w;
}

// Only for programs built before 2026-12-27: the compiler no longer emits it, a model is
// written without an invented `__type` key.
void aiml_jw_set_type(void* wv, const char* type_name) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_add_kv(w, "__type", yyjson_mut_str(w->doc, type_name));
}

void aiml_jw_set_i32(void* wv, const char* key, int32_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_add_kv(w, key, yyjson_mut_int(w->doc, static_cast<int64_t>(val)));
}

void aiml_jw_set_i64(void* wv, const char* key, int64_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_add_kv(w, key, yyjson_mut_int(w->doc, val));
}

void aiml_jw_set_f32(void* wv, const char* key, float32_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_add_kv(w, key, yyjson_mut_real(w->doc, static_cast<double>(val)));
}

void aiml_jw_set_f64(void* wv, const char* key, float64_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_add_kv(w, key, yyjson_mut_real(w->doc, val));
}

void aiml_jw_set_bool(void* wv, const char* key, int32_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_add_kv(w, key, yyjson_mut_bool(w->doc, val != 0));
}

void aiml_jw_set_str(void* wv, const char* key, const char* val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_add_kv(w, key, yyjson_mut_str(w->doc, val != nullptr ? val : ""));
}

// Arrays
void aiml_jw_arr_begin(void* wv, const char* key) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    yyjson_mut_val* const arr = yyjson_mut_arr(w->doc);
    jw_add_kv(w, key, arr);
    jw_push(w, arr);
}

void aiml_jw_arr_i32(void* wv, int32_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_arr_append(w, yyjson_mut_int(w->doc, static_cast<int64_t>(val)));
}

void aiml_jw_arr_i64(void* wv, int64_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_arr_append(w, yyjson_mut_int(w->doc, val));
}

void aiml_jw_arr_f32(void* wv, float32_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_arr_append(w, yyjson_mut_real(w->doc, static_cast<double>(val)));
}

void aiml_jw_arr_f64(void* wv, float64_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_arr_append(w, yyjson_mut_real(w->doc, val));
}

void aiml_jw_arr_bool(void* wv, int32_t val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_arr_append(w, yyjson_mut_bool(w->doc, val != 0));
}

void aiml_jw_arr_str(void* wv, const char* val) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_arr_append(w, yyjson_mut_str(w->doc, val != nullptr ? val : ""));
}

void aiml_jw_arr_end(void* wv) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_pop(w);
}

// Nested objects
void aiml_jw_obj_begin(void* wv, const char* key) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    yyjson_mut_val* const obj = yyjson_mut_obj(w->doc);
    jw_add_kv(w, key, obj);
    jw_push(w, obj);
}

void aiml_jw_obj_end(void* wv) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    jw_pop(w);
}

// Anonymous nested containers within arrays (no key)
void aiml_jw_arr_obj_begin(void* wv) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    yyjson_mut_val* const obj = yyjson_mut_obj(w->doc);
    jw_arr_append(w, obj);
    jw_push(w, obj);
}
void aiml_jw_arr_obj_end(void* wv) { jw_pop(static_cast<aiml_jw_t*>(wv)); }

void aiml_jw_arr_arr_begin(void* wv) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    yyjson_mut_val* const arr = yyjson_mut_arr(w->doc);
    jw_arr_append(w, arr);
    jw_push(w, arr);
}
void aiml_jw_arr_arr_end(void* wv) { jw_pop(static_cast<aiml_jw_t*>(wv)); }

// Map entries (same as object entries — convenience aliases)
void aiml_jw_map_i32 (void* wv, const char* key, int32_t val) { aiml_jw_set_i32(wv, key, val); }
void aiml_jw_map_i64 (void* wv, const char* key, int64_t val) { aiml_jw_set_i64(wv, key, val); }
void aiml_jw_map_f32 (void* wv, const char* key, float32_t   val) { aiml_jw_set_f32(wv, key, val); }
void aiml_jw_map_f64 (void* wv, const char* key, float64_t  val) { aiml_jw_set_f64(wv, key, val); }
void aiml_jw_map_bool(void* wv, const char* key, int32_t     val) { aiml_jw_set_bool(wv, key, val); }
void aiml_jw_map_str (void* wv, const char* key, const char* val) { aiml_jw_set_str(wv, key, val); }

char* aiml_jw_done(void* wv) {
    auto* const w = static_cast<aiml_jw_t*>(wv);
    size_t len = 0;
    // yyjson_mut_write allocates a string via the default allocator (malloc) — a RAW buffer with no
    // rc-header. The only callers are the aiml `sys.serialize` codegen (gJwDone), which treats the
    // result as an aiml rc-string (aiml_str_incref/decref reading the header at ptr-8). Returning the
    // raw yyjson buffer made those read/free 8 bytes before the allocation (Invalid read) and never
    // release it (leak: HTTP /servers.json etc., leak_probes/round3 §3). Copy into a refcounted
    // string and free the yyjson buffer exactly once.
    char* const json = yyjson_mut_write(w->doc, YYJSON_WRITE_NOFLAG, &len);
    yyjson_mut_doc_free(w->doc);
    aiml::rt::mem_release(w);
    char* ret_val{};
    if (json == nullptr) {
        ret_val = aiml_str_alloc(0);
    } else {
        char* const rc = aiml_str_alloc(len);      // rc-header + NUL, refcount=1
        if (rc != nullptr) { aiml::rt::mem_copy(rc, json, len); }       // aiml_str_alloc already NUL-terminates at [len]
        aiml::rt::mem_release(json);                          // release the raw yyjson buffer once
        ret_val = rc;
    }
    return ret_val;
}

// spec/29 §5.2a `bare`: remove `__type` from the FINISHED document, on every
// level.  After serialisation instead of during it, because the style is a
// post-processing step anyway — that way the write path (and its IR) stays
// untouched, and `bare` can falsify nothing except this one key.
static void aiml_strip_type_keys(yyjson_mut_doc* doc, yyjson_mut_val* node) {
    if (node != nullptr) {
        if (yyjson_mut_is_obj(node)) {
            static_cast<void>(yyjson_mut_obj_remove_key(node, "__type"));
            yyjson_mut_obj_iter it;
            static_cast<void>(yyjson_mut_obj_iter_init(node, &it));
            yyjson_mut_val* key{};
            for (key = yyjson_mut_obj_iter_next(&it); key != nullptr; key = yyjson_mut_obj_iter_next(&it)) {
                aiml_strip_type_keys(doc, yyjson_mut_obj_iter_get_val(key));
            }
        } else if (yyjson_mut_is_arr(node)) {
            yyjson_mut_val* elem{};
            yyjson_mut_arr_iter ait;
            static_cast<void>(yyjson_mut_arr_iter_init(node, &ait));
            for (elem = yyjson_mut_arr_iter_next(&ait); elem != nullptr; elem = yyjson_mut_arr_iter_next(&ait)) {
                aiml_strip_type_keys(doc, elem);
            }
        } else {
            // No other case.
        }
    }
}

static std::string aiml_json_bare_cpp(const char* json) {
    yyjson_doc* const in = yyjson_read(json, aiml::rt::str_length(json), YYJSON_READ_NOFLAG);
    std::string ret_val{};
    // unlesbar → unveraendert
    if (in == nullptr) {
        ret_val = std::string(json);
    } else {
        yyjson_mut_doc* const doc = yyjson_doc_mut_copy(in, nullptr);
        yyjson_doc_free(in);
        if (doc == nullptr) {
            ret_val = std::string(json);
        } else {
            aiml_strip_type_keys(doc, yyjson_mut_doc_get_root(doc));
            char* const out = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, nullptr);
            std::string res = out != nullptr ? std::string(out) : std::string(json);
            if (out != nullptr) { aiml::rt::mem_release(out); }
            yyjson_mut_doc_free(doc);
            ret_val = std::move(res);
        }
    }
    return ret_val;
}

// spec/29 §5.2c `skip_empty`: remove empty MEMBERS — "" , [] and {}.
// Not 0, not false, not null: a null is a value, not an absence (F29-18).
// Bottom up, so that an object that becomes empty through the removal of its
// members falls away itself (F29-19).  Array ELEMENTS stay,
// empty ones too — a removed entry shifts all following ones (F29-20).
static bool aiml_json_is_empty_val(const yyjson_mut_val* v) {
    bool ret_val{};
    if (v == nullptr) {
        ret_val = false;
    } else {
        if (yyjson_mut_is_str(v)) {
            const char* const t = yyjson_mut_get_str(v);
            ret_val = t != nullptr && *t == 0;
        } else {
            if (yyjson_mut_is_arr(v)) {
                ret_val = yyjson_mut_arr_size(v) == 0;
            } else {
                if (yyjson_mut_is_obj(v)) {
                    ret_val = yyjson_mut_obj_size(v) == 0;
                } else {
                    ret_val = false;
                }
            }
        }
    }
    return ret_val;
}

static void aiml_strip_empty(yyjson_mut_val* node) {
    if (node != nullptr) {
        if (yyjson_mut_is_obj(node)) {
            // Descend first (clean up below), then decide here.
            {
                yyjson_mut_obj_iter it;
                static_cast<void>(yyjson_mut_obj_iter_init(node, &it));
                yyjson_mut_val* key{};
                for (key = yyjson_mut_obj_iter_next(&it); key != nullptr; key = yyjson_mut_obj_iter_next(&it)) {
                    aiml_strip_empty(yyjson_mut_obj_iter_get_val(key));
                }
            }
            // Removing during the walk is not allowed — collect names,
            // delete afterwards.
            std::vector<std::string> gone;
            {
                yyjson_mut_obj_iter it;
                static_cast<void>(yyjson_mut_obj_iter_init(node, &it));
                yyjson_mut_val* key{};
                for (key = yyjson_mut_obj_iter_next(&it); key != nullptr; key = yyjson_mut_obj_iter_next(&it)) {
                    yyjson_mut_val* const val = yyjson_mut_obj_iter_get_val(key);
                    const char* const name = yyjson_mut_get_str(key);
                    if (name != nullptr && aiml_json_is_empty_val(val)) { gone.push_back(name); }
                }
            }
            for (const std::string& name : gone) {
                static_cast<void>(yyjson_mut_obj_remove_key(node, name.c_str()));
            }
        } else if (yyjson_mut_is_arr(node)) {
            yyjson_mut_val* elem{};
            yyjson_mut_arr_iter ait;
            static_cast<void>(yyjson_mut_arr_iter_init(node, &ait));
            for (elem = yyjson_mut_arr_iter_next(&ait); elem != nullptr; elem = yyjson_mut_arr_iter_next(&ait)) { aiml_strip_empty(elem); }
        } else {
            // No other case.
        }
    }
}

static std::string aiml_json_lean_cpp(const char* json) {
    yyjson_doc* const in = yyjson_read(json, aiml::rt::str_length(json), YYJSON_READ_NOFLAG);
    std::string ret_val{};
    if (in == nullptr) {
        ret_val = std::string(json);
    } else {
        yyjson_mut_doc* const doc = yyjson_doc_mut_copy(in, nullptr);
        yyjson_doc_free(in);
        if (doc == nullptr) {
            ret_val = std::string(json);
        } else {
            aiml_strip_empty(yyjson_mut_doc_get_root(doc));   // the ROOT stays
            char* const out = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, nullptr);
            std::string res = out != nullptr ? std::string(out) : std::string(json);
            if (out != nullptr) { aiml::rt::mem_release(out); }
            yyjson_mut_doc_free(doc);
            ret_val = std::move(res);
        }
    }
    return ret_val;
}

char* aiml_json_style_format(const char* json, int32_t pretty, const char* indent,
                             const char* newline_str, int32_t bare, int32_t skip_empty) {
    if (json == nullptr) { return aiml_strdup_cpp(""); }
    std::string work = bare != 0 ? aiml_json_bare_cpp(json) : std::string(json);
    if (skip_empty != 0) { work = aiml_json_lean_cpp(work.c_str()); }
    if (pretty == 0) { return aiml_strdup_cpp(work.c_str()); }
    return aiml_strdup_cpp(aiml_pretty_json_cpp(work.c_str(), indent, newline_str));
}

// ── Read API ──────────────────────────────────────────────────────────────────
//
// spec/29 §5.2d: reading is TOLERANT (a document that grows stays readable,
// F29-15/16) but no longer SILENT.  A missing key or a JSON `null` yields the
// caller's default; a syntax error or a value of the wrong JSON type is
// recorded in a per-thread error text (`sys.json_error`), reset by every
// top-level parse.  Numbers convert between integer and real (an `f32` field
// reads `10`, an `i32` field reads `3.0`) — before, the "wrong" kind read as 0.

static thread_local std::string g_jr_error;
static thread_local int32_t g_jr_error_count = 0;

static void jr_error(const std::string& msg) {
    static const int32_t kJrMaxErrors = 20;
    if (g_jr_error_count < kJrMaxErrors) {
        if (!g_jr_error.empty()) { g_jr_error += "\n"; }
        g_jr_error += msg;
    } else if (g_jr_error_count == kJrMaxErrors) {
        g_jr_error += "\n…";
    } else {
        // No other case.
    }
    ++g_jr_error_count;
}

static const char* jr_kind(const yyjson_val* v) {
    if (v == nullptr) { return "nothing"; }
    switch (yyjson_get_type(v)) {
        case YYJSON_TYPE_NULL: return "null";
        case YYJSON_TYPE_BOOL: return "a boolean";
        case YYJSON_TYPE_NUM:  return "a number";
        case YYJSON_TYPE_STR:  return "a string";
        case YYJSON_TYPE_ARR:  return "an array";
        case YYJSON_TYPE_OBJ:  return "an object";
        default:               return "a value";
    }
}

static std::string jr_join(const aiml_jr_t* r, const char* key) {
    std::string ret_val{};
    if (key == nullptr || (r != nullptr && r->is_content)) {
        ret_val = r != nullptr ? r->path : std::string();
    } else {
        if (r == nullptr || r->path.empty()) {
            ret_val = key;
        } else {
            ret_val = r->path + "." + key;
        }
    }
    return ret_val;
}

static std::string jr_index(const std::string& base, int32_t idx) {
    return (base.empty() ? std::string("$") : base) + "[" + std::to_string(idx) + "]";
}

static void jr_type_error(const std::string& where, const char* expected, const yyjson_val* got) {
    jr_error((where.empty() ? std::string("$") : where) + ": expected " + expected + ", got " + jr_kind(got));
}

static aiml_jr_t* jr_new(yyjson_val* v, std::string path) {
    auto* const s = new aiml_jr_t;
    s->owns_doc = false;
    s->is_content = false;
    s->old_root = false;
    s->doc = nullptr;
    s->val = v;
    s->path = std::move(path);
    return s;
}

// The member `key` of the reader's object.  The root reader of a list or a map
// has no members: its value is the content itself, whatever the key.
static yyjson_val* jr_get(const aiml_jr_t* r, const char* key) {
    if (r == nullptr || r->val == nullptr || key == nullptr) { return nullptr; }
    if (r->is_content) { return r->val; }
    // Installed programs share this runtime (libaiml.so) and may be older than it: they do
    // not call aiml_jr_root_*, but ask the root for "values"/"entries".
    if (r->old_root) {
        if (yyjson_is_arr(r->val) && aiml::rt::str_compare(key, "values") == 0) { return r->val; }
        if (yyjson_is_obj(r->val) && aiml::rt::str_compare(key, "entries") == 0
            && yyjson_obj_get(r->val, "entries") == nullptr && yyjson_obj_get(r->val, "__type") == nullptr) {
            return r->val;
        }
    }
    if (!yyjson_is_obj(r->val)) { return nullptr; }
    return yyjson_obj_get(r->val, key);
}

// Number conversions with type check: `where` names the value for the error.
static bool jr_absent(const yyjson_val* v) { return v == nullptr || yyjson_is_null(v); }

static int64_t jr_as_i64(const yyjson_val* v, int64_t def, const std::string& where) {
    int64_t ret_val{};
    if (jr_absent(v)) {
        ret_val = def;
    } else {
        if (yyjson_is_int(v)) {
            ret_val = yyjson_get_sint(v);
        } else {
            if (yyjson_is_real(v)) {
                ret_val = static_cast<int64_t>(yyjson_get_real(v));
            } else {
                if (yyjson_is_bool(v)) {
                    ret_val = yyjson_get_bool(v) ? 1 : 0;
                } else {
                    jr_type_error(where, "a number", v);
                    ret_val = def;
                }
            }
        }
    }
    return ret_val;
}

static float64_t jr_as_f64(const yyjson_val* v, float64_t def, const std::string& where) {
    float64_t ret_val{};
    if (jr_absent(v)) {
        ret_val = def;
    } else {
        if (yyjson_is_num(v)) {
            ret_val = yyjson_get_num(v);
        } else {
            jr_type_error(where, "a number", v);
            ret_val = def;
        }
    }
    return ret_val;
}

static int32_t jr_as_bool(const yyjson_val* v, int32_t def, const std::string& where) {
    int32_t ret_val{};
    if (jr_absent(v)) {
        ret_val = def;
    } else {
        if (yyjson_is_bool(v)) {
            ret_val = yyjson_get_bool(v) ? 1 : 0;
        } else {
            jr_type_error(where, "true or false", v);
            ret_val = def;
        }
    }
    return ret_val;
}

static char* jr_as_str(const yyjson_val* v, const char* def, const std::string& where) {
    char* ret_val{};
    if (jr_absent(v)) {
        ret_val = aiml_str_dup(def != nullptr ? def : "");
    } else {
        if (yyjson_is_str(v)) {
            ret_val = aiml_str_dup(yyjson_get_str(v));
        } else {
            jr_type_error(where, "a string", v);
            ret_val = aiml_str_dup(def != nullptr ? def : "");
        }
    }
    return ret_val;
}

void* aiml_jr_parse(const char* json) {
    g_jr_error.clear();
    g_jr_error_count = 0;
    void* ret_val{};
    if (json == nullptr) {
        jr_error("no document");
        ret_val = nullptr;
    } else {
        auto* const r = new aiml_jr_t;
        r->owns_doc = true;
        r->is_content = false;
        r->old_root = true;                          // until aiml_jr_root_* says what it is
        yyjson_read_err err;
        r->doc = yyjson_read_opts(const_cast<char*>(json), aiml::rt::str_length(json), YYJSON_READ_NOFLAG, nullptr, &err);
        r->val = r->doc != nullptr ? yyjson_doc_get_root(r->doc) : nullptr;
        if (r->doc == nullptr) {
            // line/column of the byte yyjson stopped at (1-based)
            size_t line = 1;
            size_t col = 1;
            for (size_t i = 0; i < err.pos && json[i] != 0; ++i) {
                if (json[i] == '\n') { ++line; col = 1; } else { ++col; }
            }
            jr_error("line " + std::to_string(line) + " column " + std::to_string(col) + ": "
                     + (err.msg != nullptr ? err.msg : "invalid JSON"));
        }
        ret_val = r;
    }
    return ret_val;
}

// What the document must be at its root (spec/29 F29-25, F29-27).  Called once,
// right after aiml_jr_parse; a `null` document reads as the default, without a finding.
// Until 2026-12-27 the wrong kind went by unnoticed: an object read as an empty list.
//
// Lists and maps were WRITTEN in a wrapper until then — {"__type":"list<T>","values":[…]},
// {"__type":"map<K:V>","entries":{…}} — and stored that way, so the wrapper is still read.
// `skip_empty` left out an empty `values`/`entries`, `bare` the `__type`.
void aiml_jr_root_object(void* rv) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    if (r == nullptr) { return; }
    r->old_root = false;
    if (jr_absent(r->val)) { return; }
    if (!yyjson_is_obj(r->val)) { jr_type_error(r->path, "an object", r->val); r->val = nullptr; }
}

static bool jr_old_type(yyjson_val* obj, const char* container) {
    yyjson_val* const type = yyjson_obj_get(obj, "__type");
    return type != nullptr && yyjson_is_str(type)
        && aiml::rt::str_compare_n(yyjson_get_str(type), container, aiml::rt::str_length(container)) == 0;
}

void aiml_jr_root_list(void* rv) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    if (r == nullptr) { return; }
    r->is_content = true;
    r->old_root = false;
    if (jr_absent(r->val) || !yyjson_is_obj(r->val)) { return; }     // the length read checks the kind
    yyjson_val* const values = yyjson_obj_get(r->val, "values");
    const size_t members = yyjson_obj_size(r->val);
    if (values != nullptr) {
        r->val = values;
        r->path = "values";
    } else if (members == 0 || (members == 1 && jr_old_type(r->val, "list<"))) {
        r->val = nullptr;                                            // an empty list with skip_empty
    } else {
        // Some other object: the length read reports it.
    }
}

// A map's values are scalars or strings, so an OBJECT under `entries` is never an entry.
void aiml_jr_root_map(void* rv) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    if (r == nullptr) { return; }
    r->is_content = true;
    r->old_root = false;
    if (jr_absent(r->val) || !yyjson_is_obj(r->val)) { return; }     // the count read checks the kind
    yyjson_val* const entries = yyjson_obj_get(r->val, "entries");
    if (entries != nullptr && yyjson_is_obj(entries)) {
        r->val = entries;
        r->path = "entries";
    } else if (yyjson_obj_size(r->val) == 1 && jr_old_type(r->val, "map<")) {
        r->val = nullptr;
    } else {
        // The entries themselves.
    }
}

const char* aiml_jr_error(void) { return g_jr_error.c_str(); }

// sys.json_error(): an owned copy of the per-thread error text.
char* aiml_sys_json_error(void) { return aiml_str_dup(g_jr_error.c_str()); }

int32_t aiml_jr_has(void* rv, const char* key) {
    return jr_absent(jr_get(static_cast<aiml_jr_t*>(rv), key)) ? 0 : 1;
}

void* aiml_jr_sub(void* rv, const char* key) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    yyjson_val* const sub = jr_get(r, key);
    void* ret_val{};
    if (jr_absent(sub)) {
        ret_val = nullptr;
    } else {
        if (!yyjson_is_obj(sub)) {
            jr_type_error(jr_join(r, key), "an object", sub);
            ret_val = nullptr;
        } else {
            ret_val = jr_new(sub, jr_join(r, key));
        }
    }
    return ret_val;
}

void aiml_jr_free(void* rv) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    if (r != nullptr) {
        if (r->owns_doc && r->doc != nullptr) { yyjson_doc_free(r->doc); }
        delete r;
    }
}

// Keyed scalars, with the caller's default for a missing key / null.
int32_t aiml_jr_i32d(void* rv, const char* key, int32_t def) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return static_cast<int32_t>(jr_as_i64(jr_get(r, key), def, jr_join(r, key)));
}
int64_t aiml_jr_i64d(void* rv, const char* key, int64_t def) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_i64(jr_get(r, key), def, jr_join(r, key));
}
float32_t aiml_jr_f32d(void* rv, const char* key, float32_t def) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return static_cast<float>(jr_as_f64(jr_get(r, key), def, jr_join(r, key)));
}
float64_t aiml_jr_f64d(void* rv, const char* key, float64_t def) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_f64(jr_get(r, key), def, jr_join(r, key));
}
int32_t aiml_jr_boold(void* rv, const char* key, int32_t def) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_bool(jr_get(r, key), def, jr_join(r, key));
}
char* aiml_jr_strd(void* rv, const char* key, const char* def) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_str(jr_get(r, key), def, jr_join(r, key));
}

int32_t aiml_jr_i32(void* rv, const char* key)  { return aiml_jr_i32d(rv, key, 0); }
// i64 through yyjson's signed 64-bit read (an `int` read truncated timestamps,
// measured 2026-10-13: 1760000000000 -> -936591360).
int64_t aiml_jr_i64(void* rv, const char* key)  { return aiml_jr_i64d(rv, key, 0); }
float32_t   aiml_jr_f32(void* rv, const char* key)  { return aiml_jr_f32d(rv, key, 0.0F); }
float64_t  aiml_jr_f64(void* rv, const char* key)  { return aiml_jr_f64d(rv, key, 0.0); }
int32_t     aiml_jr_bool(void* rv, const char* key) { return aiml_jr_boold(rv, key, 0); }
char*   aiml_jr_str(void* rv, const char* key)  { return aiml_jr_strd(rv, key, ""); }

// ── Array reads ───────────────────────────────────────────────────────────────

static yyjson_val* jr_arr(const aiml_jr_t* r, const char* key) {
    yyjson_val* const v = jr_get(r, key);
    yyjson_val* ret_val{};
    if (jr_absent(v)) {
        ret_val = nullptr;
    } else {
        if (!yyjson_is_arr(v)) {
            jr_type_error(jr_join(r, key), "an array", v);
            ret_val = nullptr;
        } else {
            ret_val = v;
        }
    }
    return ret_val;
}

// Element access does not repeat the "not an array" error of jr_arr: the
// length read (always first) reports it once.
static yyjson_val* jr_arr_quiet(const aiml_jr_t* r, const char* key) {
    yyjson_val* const v = jr_get(r, key);
    return (v != nullptr && yyjson_is_arr(v)) ? v : nullptr;
}

int32_t aiml_jr_arr_len(void* rv, const char* key) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    yyjson_val* const arr = jr_arr(r, key);
    return arr != nullptr ? static_cast<int>(yyjson_arr_size(arr)) : 0;
}

int32_t aiml_jr_arr_i32(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return static_cast<int32_t>(jr_as_i64(yyjson_arr_get(jr_arr_quiet(r, key), static_cast<size_t>(idx)), 0, jr_index(jr_join(r, key), idx)));
}
int64_t aiml_jr_arr_i64(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_i64(yyjson_arr_get(jr_arr_quiet(r, key), static_cast<size_t>(idx)), 0, jr_index(jr_join(r, key), idx));
}
float32_t aiml_jr_arr_f32(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return static_cast<float>(jr_as_f64(yyjson_arr_get(jr_arr_quiet(r, key), static_cast<size_t>(idx)), 0.0, jr_index(jr_join(r, key), idx)));
}
float64_t aiml_jr_arr_f64(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_f64(yyjson_arr_get(jr_arr_quiet(r, key), static_cast<size_t>(idx)), 0.0, jr_index(jr_join(r, key), idx));
}
int32_t aiml_jr_arr_bool(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_bool(yyjson_arr_get(jr_arr_quiet(r, key), static_cast<size_t>(idx)), 0, jr_index(jr_join(r, key), idx));
}
char* aiml_jr_arr_str(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_str(yyjson_arr_get(jr_arr_quiet(r, key), static_cast<size_t>(idx)), "", jr_index(jr_join(r, key), idx));
}

void* aiml_jr_arr_sub(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    yyjson_val* const v = yyjson_arr_get(jr_arr_quiet(r, key), static_cast<size_t>(idx));
    void* ret_val{};
    if (jr_absent(v)) {
        ret_val = nullptr;
    } else {
        std::string where = jr_index(jr_join(r, key), idx);
        if (!yyjson_is_obj(v) && !yyjson_is_arr(v)) {
            jr_type_error(where, "an object or array", v);
            ret_val = nullptr;
        } else {
            ret_val = jr_new(v, where);
        }
    }
    return ret_val;
}

// ── Map reads ─────────────────────────────────────────────────────────────────
// Maps are stored as JSON objects under a key.
// We iterate by index using yyjson_obj_iter.

static yyjson_val* jr_map_obj(const aiml_jr_t* r, const char* key) {
    yyjson_val* const v = jr_get(r, key);
    return (v != nullptr && yyjson_is_obj(v)) ? v : nullptr;
}

static yyjson_val* jr_map_nth_key(const yyjson_val* obj, int32_t idx) {
    yyjson_val* ret_val{};
    bool ret_found = false;
    if (obj == nullptr) {
        ret_val = nullptr;
    } else {
        yyjson_obj_iter iter = yyjson_obj_iter_with(obj);
        yyjson_val* key = nullptr;
        for (int32_t i = 0; i <= idx; i++) {
            key = yyjson_obj_iter_next(&iter);
            if (key == nullptr) { ret_val = nullptr; ret_found = true; break; }
        }
        if (!ret_found) {
            ret_val = key;
        }
    }
    return ret_val;
}

static yyjson_val* jr_map_nth_val(const yyjson_val* obj, int32_t idx) {
    yyjson_val* const k = jr_map_nth_key(obj, idx);
    return k != nullptr ? yyjson_obj_iter_get_val(k) : nullptr;
}

static std::string jr_map_where(const aiml_jr_t* r, const char* key, int32_t idx) {
    yyjson_val* const k = jr_map_nth_key(jr_map_obj(r, key), idx);
    const char* const name = k != nullptr ? yyjson_get_str(k) : nullptr;
    return jr_join(r, key) + "." + (name != nullptr ? name : "?");
}

int32_t aiml_jr_map_count(void* rv, const char* key) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    yyjson_val* const v = jr_get(r, key);
    int32_t ret_val{};
    if (jr_absent(v)) {
        ret_val = 0;
    } else {
        if (!yyjson_is_obj(v)) {
            jr_type_error(jr_join(r, key), "an object", v);
            ret_val = 0;
        } else {
            ret_val = static_cast<int>(yyjson_obj_size(v));
        }
    }
    return ret_val;
}

char* aiml_jr_map_key(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    yyjson_val* const k = jr_map_nth_key(jr_map_obj(r, key), idx);
    const char* const s = k != nullptr ? yyjson_get_str(k) : nullptr;
    return s != nullptr ? aiml_str_dup(s) : aiml_str_dup("");
}

int32_t aiml_jr_map_val_i32(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return static_cast<int32_t>(jr_as_i64(jr_map_nth_val(jr_map_obj(r, key), idx), 0, jr_map_where(r, key, idx)));
}
int64_t aiml_jr_map_val_i64(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_i64(jr_map_nth_val(jr_map_obj(r, key), idx), 0, jr_map_where(r, key, idx));
}
float32_t aiml_jr_map_val_f32(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return static_cast<float>(jr_as_f64(jr_map_nth_val(jr_map_obj(r, key), idx), 0.0, jr_map_where(r, key, idx)));
}
float64_t aiml_jr_map_val_f64(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_f64(jr_map_nth_val(jr_map_obj(r, key), idx), 0.0, jr_map_where(r, key, idx));
}
int32_t aiml_jr_map_val_bool(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_bool(jr_map_nth_val(jr_map_obj(r, key), idx), 0, jr_map_where(r, key, idx));
}
char* aiml_jr_map_val_str(void* rv, const char* key, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_str(jr_map_nth_val(jr_map_obj(r, key), idx), "", jr_map_where(r, key, idx));
}

// ── Value-level (keyless) array access ────────────────────────────────────────
// For sub-readers obtained via arr_sub / val_sub where r->val IS the array.

int32_t aiml_jr_val_len(void* rv) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    int32_t ret_val{};
    if (r == nullptr || r->val == nullptr) {
        ret_val = 0;
    } else {
        if (!yyjson_is_arr(r->val)) {
            jr_type_error(r->path, "an array", r->val);
            ret_val = 0;
        } else {
            ret_val = static_cast<int>(yyjson_arr_size(r->val));
        }
    }
    return ret_val;
}

static yyjson_val* jr_val_at(const aiml_jr_t* r, int32_t idx) {
    return (r != nullptr && r->val != nullptr && yyjson_is_arr(r->val)) ? yyjson_arr_get(r->val, static_cast<size_t>(idx)) : nullptr;
}

int32_t aiml_jr_val_i32(void* rv, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return static_cast<int32_t>(jr_as_i64(jr_val_at(r, idx), 0, jr_index(r != nullptr ? r->path : "", idx)));
}
int64_t aiml_jr_val_i64(void* rv, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_i64(jr_val_at(r, idx), 0, jr_index(r != nullptr ? r->path : "", idx));
}
float32_t aiml_jr_val_f32(void* rv, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return static_cast<float>(jr_as_f64(jr_val_at(r, idx), 0.0, jr_index(r != nullptr ? r->path : "", idx)));
}
float64_t aiml_jr_val_f64(void* rv, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_f64(jr_val_at(r, idx), 0.0, jr_index(r != nullptr ? r->path : "", idx));
}
int32_t aiml_jr_val_bool(void* rv, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_bool(jr_val_at(r, idx), 0, jr_index(r != nullptr ? r->path : "", idx));
}
char* aiml_jr_val_str(void* rv, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    return jr_as_str(jr_val_at(r, idx), "", jr_index(r != nullptr ? r->path : "", idx));
}

void* aiml_jr_val_sub(void* rv, int32_t idx) {
    auto* const r = static_cast<aiml_jr_t*>(rv);
    yyjson_val* const v = jr_val_at(r, idx);
    void* ret_val{};
    if (jr_absent(v)) {
        ret_val = nullptr;
    } else {
        std::string where = jr_index(r != nullptr ? r->path : "", idx);
        if (!yyjson_is_obj(v) && !yyjson_is_arr(v)) {
            jr_type_error(where, "an object or array", v);
            ret_val = nullptr;
        } else {
            ret_val = jr_new(v, where);
        }
    }
    return ret_val;
}

} // extern "C"
