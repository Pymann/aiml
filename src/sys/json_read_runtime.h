#pragma once

#include "float_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* spec/76 §1: the aiml `json` value — a parsed JSON document navigated as a tree
 * of borrowed nodes.  Modelled on the yaml wrapper (spec/60): one owned document
 * handle (ptr<json_doc>, released at owner drop — spec/61 Class 4) plus borrowed
 * navigation nodes (ptr<json_node>) that live as long as the document.  Backed by
 * the vendored yyjson reader (src/core/yyjson). Read-only; writing is a later slice. */

void* aiml_json_parse(const char* source);
void* aiml_json_parse_file(const char* path);
char* aiml_json_error(void* raw);
void aiml_json_free(void* raw);
void* aiml_json_root(void* raw);
int32_t aiml_json_kind(void* raw);
int32_t aiml_json_size(void* raw);
char* aiml_json_scalar(void* raw);
char* aiml_json_dump(void* raw);
void* aiml_json_item(void* raw, int32_t index);
char* aiml_json_key(void* raw, int32_t index);
void* aiml_json_value(void* raw, int32_t index);
void* aiml_json_get(void* raw, const char* key);
int64_t aiml_json_as_int(void* raw);
float64_t aiml_json_as_float(void* raw);
int32_t aiml_json_as_bool(void* raw);

#ifdef __cplusplus
}
#endif
