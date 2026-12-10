#pragma once
#include "float_types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Plain-C structs that mirror the LLVM struct layouts ──────────────────
 *  vec2  = {f32, f32}
 *  vec3  = {f32, f32, f32, f32}   (4th float = 0 padding, 16-byte aligned)
 *  vec4  = {f32, f32, f32, f32}
 *  quat  = {f32, f32, f32, f32}   (x, y, z, w — w=1 for identity)
 *  mat4  = {f32[16]}              (column-major)
 *  ivec2 = {i32, i32}
 *  ivec3 = {i32, i32, i32, i32}  (4th int = 0 padding)
 */
typedef struct { float32_t x; float32_t y;           } AimlVec2;
typedef struct { float32_t x; float32_t y; float32_t z; float32_t _w;   } AimlVec3;   /* _w always 0 for 3-D ops */
typedef struct { float32_t x; float32_t y; float32_t z; float32_t w;    } AimlVec4;
typedef struct { float32_t x; float32_t y; float32_t z; float32_t w;    } AimlQuat;
typedef struct { float32_t m[16];          } AimlMat4;
typedef struct { int32_t x; int32_t y;         } AimlIVec2;
typedef struct { int32_t x; int32_t y; int32_t z; int32_t _w; } AimlIVec3;

/* AimlBuffer (matches buffer<f32> layout used by mat4_to_buffer) */
typedef struct {
    int32_t size;       /* used bytes */
    int32_t capacity;   /* allocated bytes */
    int32_t read_idx;
    int32_t write_idx;
    float32_t*  data;
} AimlMathBuffer;

/* ── vec2 ─────────────────────────────────────────────────────────────── */
void  aiml_math_vec2_add      (const AimlVec2* a, const AimlVec2* b, AimlVec2* o);
void  aiml_math_vec2_sub      (const AimlVec2* a, const AimlVec2* b, AimlVec2* o);
void  aiml_math_vec2_mul      (const AimlVec2* a, const AimlVec2* b, AimlVec2* o);
void  aiml_math_vec2_scale    (const AimlVec2* a, float32_t s, AimlVec2* o);
void  aiml_math_vec2_div      (const AimlVec2* a, float32_t s, AimlVec2* o);
void  aiml_math_vec2_neg      (const AimlVec2* a, AimlVec2* o);
float32_t aiml_math_vec2_dot      (const AimlVec2* a, const AimlVec2* b);
float32_t aiml_math_vec2_length   (const AimlVec2* a);
float32_t aiml_math_vec2_length_sq(const AimlVec2* a);
void  aiml_math_vec2_normalize(const AimlVec2* a, AimlVec2* o);
void  aiml_math_vec2_lerp     (const AimlVec2* a, const AimlVec2* b, float32_t t, AimlVec2* o);
float32_t aiml_math_vec2_distance (const AimlVec2* a, const AimlVec2* b);
float32_t aiml_math_vec2_angle    (const AimlVec2* a);
void  aiml_math_vec2_perp     (const AimlVec2* a, AimlVec2* o);
int32_t   aiml_math_vec2_eq       (const AimlVec2* a, const AimlVec2* b);

/* ── vec3 ─────────────────────────────────────────────────────────────── */
void  aiml_math_vec3_add      (const AimlVec3* a, const AimlVec3* b, AimlVec3* o);
void  aiml_math_vec3_sub      (const AimlVec3* a, const AimlVec3* b, AimlVec3* o);
void  aiml_math_vec3_mul      (const AimlVec3* a, const AimlVec3* b, AimlVec3* o);
void  aiml_math_vec3_scale    (const AimlVec3* a, float32_t s, AimlVec3* o);
void  aiml_math_vec3_div      (const AimlVec3* a, float32_t s, AimlVec3* o);
void  aiml_math_vec3_neg      (const AimlVec3* a, AimlVec3* o);
float32_t aiml_math_vec3_dot      (const AimlVec3* a, const AimlVec3* b);
void  aiml_math_vec3_cross    (const AimlVec3* a, const AimlVec3* b, AimlVec3* o);
float32_t aiml_math_vec3_length   (const AimlVec3* a);
float32_t aiml_math_vec3_length_sq(const AimlVec3* a);
void  aiml_math_vec3_normalize(const AimlVec3* a, AimlVec3* o);
void  aiml_math_vec3_lerp     (const AimlVec3* a, const AimlVec3* b, float32_t t, AimlVec3* o);
float32_t aiml_math_vec3_distance (const AimlVec3* a, const AimlVec3* b);
void  aiml_math_vec3_reflect  (const AimlVec3* v, const AimlVec3* n, AimlVec3* o);
void  aiml_math_vec3_refract  (const AimlVec3* v, const AimlVec3* n, float32_t eta, AimlVec3* o);
int32_t   aiml_math_vec3_eq       (const AimlVec3* a, const AimlVec3* b);

/* ── vec4 ─────────────────────────────────────────────────────────────── */
void  aiml_math_vec4_add      (const AimlVec4* a, const AimlVec4* b, AimlVec4* o);
void  aiml_math_vec4_sub      (const AimlVec4* a, const AimlVec4* b, AimlVec4* o);
void  aiml_math_vec4_mul      (const AimlVec4* a, const AimlVec4* b, AimlVec4* o);
void  aiml_math_vec4_scale    (const AimlVec4* a, float32_t s, AimlVec4* o);
void  aiml_math_vec4_div      (const AimlVec4* a, float32_t s, AimlVec4* o);
void  aiml_math_vec4_neg      (const AimlVec4* a, AimlVec4* o);
void  aiml_math_vec4_lerp     (const AimlVec4* a, const AimlVec4* b, float32_t t, AimlVec4* o);
int32_t   aiml_math_vec4_eq       (const AimlVec4* a, const AimlVec4* b);

/* ── quat ─────────────────────────────────────────────────────────────── */
void  aiml_math_quat_identity     (AimlQuat* o);
void  aiml_math_quat_axis_angle   (const AimlVec3* axis, float32_t angle, AimlQuat* o);
void  aiml_math_quat_euler        (float32_t ex, float32_t ey, float32_t ez, AimlQuat* o);
void  aiml_math_quat_mul          (const AimlQuat* a, const AimlQuat* b, AimlQuat* o);
void  aiml_math_quat_normalize    (const AimlQuat* q, AimlQuat* o);
void  aiml_math_quat_inverse      (const AimlQuat* q, AimlQuat* o);
void  aiml_math_quat_rotate_vec3  (const AimlQuat* q, const AimlVec3* v, AimlVec3* o);
void  aiml_math_quat_lerp         (const AimlQuat* a, const AimlQuat* b, float32_t t, AimlQuat* o);
void  aiml_math_quat_slerp        (const AimlQuat* a, const AimlQuat* b, float32_t t, AimlQuat* o);
void  aiml_math_quat_to_mat4      (const AimlQuat* q, AimlMat4* o);
void  aiml_math_mat4_to_quat      (const AimlMat4* m, AimlQuat* o);

/* ── mat4 ─────────────────────────────────────────────────────────────── */
void  aiml_math_mat4_identity    (AimlMat4* o);
void  aiml_math_mat4_mul         (const AimlMat4* a, const AimlMat4* b, AimlMat4* o);
void  aiml_math_mat4_mul_vec4    (const AimlMat4* m, const AimlVec4* v, AimlVec4* o);
void  aiml_math_mat4_translate   (const AimlVec3* v, AimlMat4* o);
void  aiml_math_mat4_rotate      (const AimlVec3* axis, float32_t angle, AimlMat4* o);
void  aiml_math_mat4_rotate_x    (float32_t a, AimlMat4* o);
void  aiml_math_mat4_rotate_y    (float32_t a, AimlMat4* o);
void  aiml_math_mat4_rotate_z    (float32_t a, AimlMat4* o);
void  aiml_math_mat4_scale       (const AimlVec3* v, AimlMat4* o);
void  aiml_math_mat4_perspective (float32_t fov, float32_t aspect, float32_t nearZ, float32_t farZ, AimlMat4* o);
void  aiml_math_mat4_ortho       (float32_t l, float32_t r, float32_t b, float32_t t, float32_t nearZ, float32_t farZ, AimlMat4* o);
void  aiml_math_mat4_lookat      (const AimlVec3* eye, const AimlVec3* center, const AimlVec3* up, AimlMat4* o);
void  aiml_math_mat4_inverse     (const AimlMat4* m, AimlMat4* o);
void  aiml_math_mat4_transpose   (const AimlMat4* m, AimlMat4* o);
void* aiml_math_mat4_to_buffer   (const AimlMat4* m);   /* returns heap-alloc'd AimlMathBuffer* */
float32_t aiml_math_mat4_get         (const AimlMat4* m, int32_t row, int32_t col);
void  aiml_math_mat4_set         (AimlMat4* m, int32_t row, int32_t col, float32_t v);

/* ── ivec ─────────────────────────────────────────────────────────────── */
void aiml_math_ivec2_add          (const AimlIVec2* a, const AimlIVec2* b, AimlIVec2* o);
void aiml_math_ivec2_div          (const AimlIVec2* a, int32_t s, AimlIVec2* o);
void aiml_math_ivec2_to_vec2      (const AimlIVec2* a, AimlVec2* o);
void aiml_math_vec2_to_ivec2      (const AimlVec2* a, AimlIVec2* o);
void aiml_math_ivec3_add          (const AimlIVec3* a, const AimlIVec3* b, AimlIVec3* o);

/* ── list / raw-array reductions ──────────────────────────────────────── */
float32_t aiml_math_fmin_list(const float32_t* d, int32_t n);
float32_t aiml_math_fmax_list(const float32_t* d, int32_t n);

/* ── random ───────────────────────────────────────────────────────────── */
/* math.random(lo, hi) -> f32 — uniform in [lo, hi).
 * math.random_int(lo, hi) -> i32 — uniform integer in [lo, hi).
 * Thread-safe (thread_local mt19937, seeded from random_device on first use).
 */
float32_t   aiml_math_random_f32(float32_t lo, float32_t hi);
int32_t aiml_math_random_int(int32_t lo, int32_t hi);
char*   aiml_math_random_hex(int32_t nbytes);   /* CSPRNG hex (RAND_bytes); refcounted result */

#ifdef __cplusplus
}
#endif
