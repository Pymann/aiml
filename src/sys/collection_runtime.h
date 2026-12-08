// list / map helpers implemented in the runtime (spec/10 F10-20..22).
#pragma once
#include <cstdint>

// Element kinds for aiml_list_sort (the compiler maps the element type).
enum AimlSortKind : int32_t {
    AIML_SORT_I8 = 1, AIML_SORT_U8, AIML_SORT_I16, AIML_SORT_U16, AIML_SORT_I32, AIML_SORT_U32,
    AIML_SORT_I64, AIML_SORT_U64, AIML_SORT_F32, AIML_SORT_F64, AIML_SORT_STRING
};

extern "C" {
// Stable in-place sort of a list's elements, O(n log n); NaN sorts last.
void    aiml_list_sort(void* listPtr, int32_t kind, int32_t descending);
// list<string>.join(sep) → a new managed string.
char*   aiml_list_join(void* listPtr, const char* sep);
// map<string:V>.keys() → every key (copies) appended to `out`, in byte order.
int32_t aiml_map_keys_fill(void* mapPtr, void* out);
}

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of collection_runtime.cpp that compiled AIML code calls by name. */
int32_t aiml_cap_get(const void* c);
int32_t aiml_cap_set(const void* c, int32_t n, int32_t len);
int32_t aiml_cap_exceeds(const void* c, int32_t new_len);
void aiml_cap_forget(const void* c);
void aiml_cap_copy(const void* from, const void* to);
char* aiml_capacity_message(int32_t new_len, const void* c);
int32_t aiml_str_len_safe(const char* s);
void* aiml_darr_new(int64_t count, int64_t elem_size);
int32_t aiml_darr_len(const void* data);
void aiml_darr_free(void* data);
#ifdef __cplusplus
}
#endif

