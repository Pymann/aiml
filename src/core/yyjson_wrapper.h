#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#include "../sys/float_types.h"
#include <stdint.h>

// ---------------------------------------------------------------------------
// AIML JSON Write API  (aiml_jw_*)
//
// Usage pattern (for struct Vec2 { i32 x, i32 y }):
//   void* w = aiml_jw_new();
//   aiml_jw_set_type(w, "Vec2");
//   aiml_jw_set_i32(w, "x", 10);
//   aiml_jw_set_i32(w, "y", 20);
//   char* json = aiml_jw_done(w);   // heap-allocated, caller owns
// ---------------------------------------------------------------------------

void*  aiml_jw_new();
void*  aiml_jw_new_arr();                       // the root is an array (a list on its own)
void   aiml_jw_set_type(void* wv, const char* type_name);
void   aiml_jw_set_i32 (void* wv, const char* key, int32_t val);
void   aiml_jw_set_i64 (void* wv, const char* key, int64_t val);
void   aiml_jw_set_f32 (void* wv, const char* key, float32_t val);
void   aiml_jw_set_f64 (void* wv, const char* key, float64_t val);
void   aiml_jw_set_bool(void* wv, const char* key, int32_t val);
void   aiml_jw_set_str (void* wv, const char* key, const char* val);

// Arrays — usage: arr_begin, (arr_*  per element), arr_end
void   aiml_jw_arr_begin(void* wv, const char* key);
void   aiml_jw_arr_i32  (void* wv, int32_t val);
void   aiml_jw_arr_i64  (void* wv, int64_t val);
void   aiml_jw_arr_f32  (void* wv, float32_t val);
void   aiml_jw_arr_f64  (void* wv, float64_t val);
void   aiml_jw_arr_bool (void* wv, int32_t val);
void   aiml_jw_arr_str  (void* wv, const char* val);
void   aiml_jw_arr_end  (void* wv);

// Nested objects — usage: obj_begin, (set_* / arr_begin…arr_end per field), obj_end
void   aiml_jw_obj_begin(void* wv, const char* key);
void   aiml_jw_obj_end  (void* wv);

// Anonymous nested containers within arrays (no key)
void   aiml_jw_arr_obj_begin(void* wv);  // open object in array
void   aiml_jw_arr_obj_end  (void* wv);  // close object in array
void   aiml_jw_arr_arr_begin(void* wv);  // open sub-array in array
void   aiml_jw_arr_arr_end  (void* wv);  // close sub-array in array

// Map entries within an open object — key-value pairs, each key is a string
// (open with obj_begin / close with obj_end)
void   aiml_jw_map_i32  (void* wv, const char* key, int32_t val);
void   aiml_jw_map_i64  (void* wv, const char* key, int64_t val);
void   aiml_jw_map_f32  (void* wv, const char* key, float32_t val);
void   aiml_jw_map_f64  (void* wv, const char* key, float64_t val);
void   aiml_jw_map_bool (void* wv, const char* key, int32_t val);
void   aiml_jw_map_str  (void* wv, const char* key, const char* val);

// Finish: returns heap-allocated JSON string (caller must free() it).
char*  aiml_jw_done(void* wv);

// ---------------------------------------------------------------------------
// AIML JSON Read API  (aiml_jr_*)
//
// Usage pattern:
//   void* r = aiml_jr_parse(json_str);
//   int32_t x = aiml_jr_i32(r, "x");
//   void*   sub = aiml_jr_sub(r, "pos");    // sub-object reader
//   int32_t px = aiml_jr_i32(sub, "x");
//   aiml_jr_free(sub);                       // free sub (does NOT free the doc)
//   aiml_jr_free(r);                         // free root (frees the doc)
// ---------------------------------------------------------------------------

void*    aiml_jr_parse  (const char* json);           // resets the per-thread error text
const char* aiml_jr_error(void);                       // "" = the last parse/read was clean (spec/29 §5.2d)
int32_t      aiml_jr_has    (void* rv, const char* key);    // 1 = key present and not null
void*    aiml_jr_sub    (void* rv, const char* key);  // returns sub-reader (non-owning doc)
void     aiml_jr_free   (void* rv);

int32_t  aiml_jr_i32    (void* rv, const char* key);
int64_t  aiml_jr_i64    (void* rv, const char* key);
float32_t    aiml_jr_f32    (void* rv, const char* key);
float64_t   aiml_jr_f64    (void* rv, const char* key);
int32_t      aiml_jr_bool   (void* rv, const char* key);
char*    aiml_jr_str    (void* rv, const char* key);   // heap copy, caller frees
// with the caller's default for a missing key / null
int32_t  aiml_jr_i32d   (void* rv, const char* key, int32_t def);
int64_t  aiml_jr_i64d   (void* rv, const char* key, int64_t def);
float32_t    aiml_jr_f32d   (void* rv, const char* key, float32_t def);
float64_t   aiml_jr_f64d   (void* rv, const char* key, float64_t def);
int32_t      aiml_jr_boold  (void* rv, const char* key, int32_t def);
char*    aiml_jr_strd   (void* rv, const char* key, const char* def);  // heap copy

// Arrays
int32_t      aiml_jr_arr_len (void* rv, const char* key);
int32_t  aiml_jr_arr_i32 (void* rv, const char* key, int32_t idx);
int64_t  aiml_jr_arr_i64 (void* rv, const char* key, int32_t idx);
float32_t    aiml_jr_arr_f32 (void* rv, const char* key, int32_t idx);
float64_t   aiml_jr_arr_f64 (void* rv, const char* key, int32_t idx);
int32_t      aiml_jr_arr_bool(void* rv, const char* key, int32_t idx);
char*    aiml_jr_arr_str (void* rv, const char* key, int32_t idx);  // heap copy
void*    aiml_jr_arr_sub (void* rv, const char* key, int32_t idx);  // sub-reader for obj/arr element

// Maps (string keys, homogeneous values)
int32_t      aiml_jr_map_count  (void* rv, const char* key);
char*    aiml_jr_map_key    (void* rv, const char* key, int32_t idx);  // heap copy
int32_t  aiml_jr_map_val_i32(void* rv, const char* key, int32_t idx);
int64_t  aiml_jr_map_val_i64(void* rv, const char* key, int32_t idx);
float32_t    aiml_jr_map_val_f32(void* rv, const char* key, int32_t idx);
float64_t   aiml_jr_map_val_f64(void* rv, const char* key, int32_t idx);
int32_t      aiml_jr_map_val_bool(void* rv, const char* key, int32_t idx);
char*    aiml_jr_map_val_str(void* rv, const char* key, int32_t idx);  // heap copy

// Value-level array access (keyless) — for readers obtained via arr_sub
// where r->val IS the array/object itself
int32_t      aiml_jr_val_len     (void* rv);                   // array length of r->val
int32_t  aiml_jr_val_i32     (void* rv, int32_t idx);
int64_t  aiml_jr_val_i64     (void* rv, int32_t idx);
float32_t    aiml_jr_val_f32     (void* rv, int32_t idx);
float64_t   aiml_jr_val_f64     (void* rv, int32_t idx);
int32_t      aiml_jr_val_bool    (void* rv, int32_t idx);
char*    aiml_jr_val_str     (void* rv, int32_t idx);           // heap copy
void*    aiml_jr_val_sub     (void* rv, int32_t idx);           // sub-reader for element

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of yyjson_wrapper.cpp that compiled AIML code calls by name. */
char* aiml_json_style_format(const char* json, int32_t pretty, const char* indent, const char* newline_str, int32_t bare, int32_t skip_empty);
char* aiml_sys_json_error(void);
// once after aiml_jr_parse: what the root must be (reads the old wrappers, too)
void  aiml_jr_root_object(void* rv);
void  aiml_jr_root_list(void* rv);
void  aiml_jr_root_map(void* rv);
#ifdef __cplusplus
}
#endif

