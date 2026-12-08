#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

void* aiml_yaml_parse(const char* source);
void* aiml_yaml_parse_file(const char* path);
char* aiml_yaml_error(void* raw);
void aiml_yaml_free(void* raw);
void* aiml_yaml_root(void* raw);
int32_t aiml_yaml_kind(void* raw);
int32_t aiml_yaml_size(void* raw);
char* aiml_yaml_scalar(void* raw);
int32_t aiml_yaml_line(void* raw);
int32_t aiml_yaml_column(void* raw);
char* aiml_yaml_dump(void* raw);
void* aiml_yaml_item(void* raw, int32_t index);
char* aiml_yaml_key(void* raw, int32_t index);
void* aiml_yaml_value(void* raw, int32_t index);
void* aiml_yaml_get(void* raw, const char* key);

#ifdef __cplusplus
/* spec/60: error-tolerant lexer for highlighting; fills list<i32> with triples. */
int32_t aiml_yaml_tokens(const char* text, void* out_list);

}
#endif
