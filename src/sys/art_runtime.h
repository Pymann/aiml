// art_runtime.h: declarations of the runtime functions that art_runtime.cpp defines.
#pragma once
#include "float_types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of art_runtime.cpp that compiled AIML code calls by name. */
void* aiml_art_decode_texture(void* webp_buf);
int32_t aiml_art_pick_webp(void* dst_buf, int32_t dw, int32_t dh, int32_t mode);
int32_t aiml_art_pick_source(void);
void* aiml_art_source_texture(int32_t dw, int32_t dh, int32_t mode, float32_t panx, float32_t pany);
int32_t aiml_art_encode_source(void* dst_buf, int32_t dw, int32_t dh, int32_t mode, float32_t panx, float32_t pany);
#ifdef __cplusplus
}
#endif
