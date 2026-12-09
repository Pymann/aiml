// img_runtime.h: declarations of the runtime functions that img_runtime.cpp defines.
#pragma once
#include "float_types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of img_runtime.cpp that compiled AIML code calls by name. */
int64_t aiml_img_decode(void* dst_buf, const void* src_data, int32_t src_len);
int32_t aiml_img_encode_webp(void* dst_buf, const void* src_data, int32_t src_len, int32_t width, int32_t height, int32_t quality);
int32_t aiml_img_encode_png(void* dst_buf, const void* src_data, int32_t src_len, int32_t width, int32_t height);
int32_t aiml_img_resize_crop(void* dst_buf, const void* src_data, int32_t src_len, int32_t sw, int32_t sh, int32_t dw, int32_t dh, int32_t mode, float32_t panx, float32_t pany);
#ifdef __cplusplus
}
#endif
