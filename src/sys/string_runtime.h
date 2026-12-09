#pragma once
#include "float_types.h"
#include <cstdint>
#include <cstddef>  // size_t

extern "C" {

// ── Refcounted string allocator ──────────────────────────────────────────────
// All runtime-allocated strings should go through aiml_str_alloc/dup so that
// aiml_str_incref/decref can manage their lifetime.  Literals (rodata) work
// transparently — incref/decref no-op on them via a magic-header check.
//
// `len` is size_t to match `malloc(size_t)` and `strlen(...)` return types
// for clean drop-in replacement in `__aiml_str_concat` & friends (which use
// ctx.getSizeType() — i64 on x86_64, i32 on wasm32).  Internal storage is
// uint32 refcount, so practical max string is 4GB which we'll never hit.
char* aiml_str_alloc(size_t len);
// Immortal refcounted "" (spec/61): default for unset model string fields — safe to decref at
// drops-on free (no-op) while `.len`/strlen see an empty string. See string_runtime.cpp.
char* aiml_str_empty(void);
// Instrumented strcmp used by AIML string ==/!= : delegates to strcmp but logs
// (to stderr) when either operand is a corrupt/dangling pointer (bad magic AND
// unterminated within 256 bytes) — pinpoints bad comparisons right before an OOB.
int32_t   aiml_dbg_strcmp(const char* a, const char* b);
char* aiml_str_dup(const char* s);
char* aiml_str_ndup(const char* s, size_t len);
// Appends an owned copy of s[0..len) to a list<string> (the {size,cap,data} list a
// runtime fill function receives).  Out of memory aborts (checked_alloc.h); a null list is a no-op.
void aiml_list_push_str_copy(void* list_ptr, const char* s, size_t len);
void  aiml_str_incref(char* s);
void  aiml_str_decref(char* s);

// ── spec/61 §7 managed string-local assignment helpers ───────────────────────
// A "managed" local string slot holds EITHER nullptr OR exactly one owned RC reference.
// These maintain that invariant; they must only be applied to normalized managed slots
// (not to raw/borrowed member slots). They never read a header before a foreign address:
// dup reads only the source CONTENT; the old value is decref'd via the slot invariant, not
// via magic-guessing on an arbitrary pointer.
//
// COPY: acquire an independent reference to `src` (dup) BEFORE releasing the old slot value.
// `src` must be a live, NUL-terminated borrowed string, or null. Returns 0 on allocation
// failure (leaving *dst unchanged, old value intact); 1 on success.
int32_t aiml_str_assign_copy(char** dst, const char* src);
// MOVE: `next` transfers a separate owned RC reference (or null) into the slot; the old slot
// value is released. The caller must exclude a no-transfer self-assignment.
void    aiml_str_assign_move(char** dst, char* next);
// SHARE (spec/61 §4, AIML_MEM_V3): incref `src` (share its buffer) and release the old slot
// value — secure-before-release, so self-assignment `set:[x,x]` is a safe no-op. `src` may be a
// managed buffer, a literal, or the immortal "" (incref no-ops on the latter two). Immutable
// strings make sharing observationally identical to copying (no dup).
int32_t aiml_str_assign_share(char** dst, char* src);
// spec/61 §4.1: a reference the caller owns — the same buffer (incref) when `s` is managed,
// otherwise a managed copy.  Never the foreign pointer itself.
char*   aiml_str_share(char* s);
// TAKE: read the slot value and null the slot (ownership handed to the caller). Used at a
// committed move-out point so the slot's scope-drop / next decref-old is a null no-op.
char*   aiml_str_take_local(char** src);

// string.lower() -> string — all ASCII uppercase to lowercase
char* aiml_str_lower(const char* s);

// string.upper() -> string — all ASCII lowercase to uppercase
char* aiml_str_upper(const char* s);

// string.title() -> string — capitalize first char of every word, lowercase
// the rest.  Word separators: whitespace, `-`, and `_`.  Useful for turning
// snake_case ids into display labels: "smith_touch" -> "Smith Touch".
char* aiml_str_title(const char* s);

// string.trim() -> string — strip leading+trailing whitespace
char* aiml_str_trim(const char* s);

// string.replace(old, new) -> string — replace all occurrences
char* aiml_str_replace(const char* s, const char* old_str, const char* new_str);

// string.split(delimiter) -> list<string>  (fills AimlListRaw via out-pointer)
// Returns number of parts written.
int32_t aiml_str_split_fill(const char* s, const char* delim, void* list_ptr);

// string.parse_i32() -> i32 — like atoi but returns 0 for null/empty
int32_t aiml_str_parse_i32(const char* s);

// string.parse_f32() -> f32 — like strtof but returns 0.0 for null/empty
float32_t aiml_str_parse_f32(const char* s);
float64_t aiml_str_parse_f64(const char* s);
char* aiml_sys_format_fixed(float64_t value, int32_t decimals);

}

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of string_runtime.cpp that compiled AIML code calls by name. */
void aiml_trace_fre_log(const char* tag, void* h, int32_t rc);
void aiml_iface_elem_free(void* slot, int32_t methodCount);
void aiml_list_free(void* list_ptr, int32_t elemKind, int64_t elemSize, void* serNodes, int32_t serNodesCount);
void aiml_list_clear_elems(void* list_ptr, int32_t elemKind, int64_t elemSize, void* serNodes, int32_t serNodesCount);
void aiml_list_pop_free(void* list_ptr, int32_t elemKind, int64_t elemSize, void* serNodes, int32_t serNodesCount);
void* aiml_list_handle_new(void);
void aiml_list_handle_incref(void* h);
void aiml_list_handle_release(void* h, int32_t elemKind, int64_t elemSize, void* serNodes, int32_t serNodesCount);
void* aiml_list_handle_copy(void* src, int64_t elemSize, int32_t elemKind);
void aiml_list_retain_elems(void* list, int64_t elemSize, const void* nodes, int32_t n_nodes);
void* aiml_buffer_handle_new(void);
void aiml_buffer_handle_incref(void* h);
void aiml_buffer_handle_release(void* h);
void* aiml_buffer_handle_copy(void* src);
void aiml_map_free(void* map_ptr, int32_t keyKind, int64_t keyStride, int32_t valKind, int64_t valStride, void* valNodes, int32_t valNodesCount);
void* aiml_map_handle_new(void);
void aiml_map_handle_incref(void* h);
void aiml_map_handle_release(void* h, int32_t keyKind, int64_t keyStride, int32_t valKind, int64_t valStride, void* valNodes, int32_t valNodesCount);
void* aiml_map_handle_copy(void* src, int64_t keyStride, int64_t valStride, int32_t keyKind, int32_t valKind);
char* aiml_index_message(int32_t index, int32_t len);
#ifdef __cplusplus
}
#endif

