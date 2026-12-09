// os_input_runtime.h: declarations of the runtime functions that os_input_runtime.cpp defines.
#pragma once
#include "float_types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of os_input_runtime.cpp that compiled AIML code calls by name. */
int32_t aiml_os_input_available(void);
int32_t aiml_os_text(const char* s);
void aiml_os_scroll(float32_t dx, float32_t dy);
void aiml_os_mouse_move(int32_t root_x, int32_t root_y);
void aiml_os_mouse_down(int32_t btn);
void aiml_os_mouse_up(int32_t btn);
void aiml_os_key_down(const char* name);
void aiml_os_key_up(const char* name);
int32_t aiml_os_pointer_x(void);
int32_t aiml_os_pointer_y(void);
#ifdef __cplusplus
}
#endif
