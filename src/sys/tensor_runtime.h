#pragma once
// tensor_runtime.h — AIML Tensor Runtime (C-Interface)
// Opaque tensor handle: i8* → AimlTensor*

#include "float_types.h"
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

// ── Arena (call once before training to pre-allocate all ephemeral memory) ──
void    aiml_tensor_arena_init(int32_t megabytes);
void    aiml_tensor_arena_free(void);   // free arena memory (call at worker end)

// ── Lifecycle ───────────────────────────────────────────────────────────
void*   aiml_tensor_zeros(const int32_t* shape, int32_t ndim);
void*   aiml_tensor_ones(const int32_t* shape, int32_t ndim);
void*   aiml_tensor_randn(const int32_t* shape, int32_t ndim, float32_t mean, float32_t stddev);
// spec/50 §15: set the seed of the tensor runtime's own, platform-independent generator.
void    aiml_tensor_seed(int64_t seed);
// spec/50 §14.1: exempt a tensor from begin_graph's collection (index/constant tensors).
void    aiml_tensor_keep(void* tv);
void*   aiml_tensor_from_data(const float32_t* data, const int32_t* shape, int32_t ndim);
void*   aiml_tensor_clone(void* tv);
void    aiml_tensor_free(void* tv);

// ── In-place accumulation (no allocation) ────────────────────────────────
void    aiml_tensor_fma_inplace(void* tv, void* sv, float32_t scale);      // t[i] += s[i] * scale
void    aiml_tensor_fma_sq_inplace(void* tv, void* sv, float32_t scale);   // t[i] += s[i]^2 * scale
void    aiml_tensor_fma_abs_inplace(void* tv, void* sv, float32_t scale);  // t[i] += |s[i]| * scale

// ── Scalar access ───────────────────────────────────────────────────────
float32_t   aiml_tensor_get_flat(void* tv, int32_t idx);
void    aiml_tensor_set_flat(void* tv, int32_t idx, float32_t val);
float32_t   aiml_tensor_item(void* tv);  // scalar tensor → float

// ── Shape / metadata ────────────────────────────────────────────────────
int32_t aiml_tensor_shape(void* tv, int32_t dim);
int32_t aiml_tensor_ndim(void* tv);
int32_t aiml_tensor_size(void* tv);
float32_t*  aiml_tensor_data_ptr(void* tv);

// ── View operations ─────────────────────────────────────────────────────
void*   aiml_tensor_reshape(void* tv, const int32_t* shape, int32_t ndim);
void*   aiml_tensor_transpose(void* tv, int32_t d0, int32_t d1);
void*   aiml_tensor_slice(void* tv, int32_t dim, int32_t start, int32_t end);

// ── Elementwise ops (return new tensor) ─────────────────────────────────
void*   aiml_tensor_add(void* av, void* bv);
void*   aiml_tensor_sub(void* av, void* bv);
void*   aiml_tensor_mul(void* av, void* bv);
void*   aiml_tensor_div(void* av, void* bv);
void*   aiml_tensor_mul_scalar(void* tv, float32_t s);
void*   aiml_tensor_neg(void* tv);

// ── Matmul ──────────────────────────────────────────────────────────────
void*   aiml_tensor_matmul(void* av, void* bv);

// ── Reduction ───────────────────────────────────────────────────────────
void*   aiml_tensor_sum(void* tv, int32_t dim);       // dim=-1 → all
void*   aiml_tensor_mean(void* tv, int32_t dim);

// ── Unary math ──────────────────────────────────────────────────────────
void*   aiml_tensor_exp(void* tv);
void*   aiml_tensor_log_op(void* tv);
void*   aiml_tensor_tanh_op(void* tv);
void*   aiml_tensor_relu(void* tv);
void*   aiml_tensor_gelu(void* tv);

// ── Composite ops ───────────────────────────────────────────────────────
void*   aiml_tensor_softmax(void* tv, int32_t dim);
void*   aiml_tensor_log_softmax(void* tv, int32_t dim);
void*   aiml_tensor_layer_norm(void* tv, void* gv, void* bv, float32_t eps);
void*   aiml_tensor_embedding_lookup(void* wv, void* id_tensor, int32_t seq_len);
void*   aiml_tensor_cross_entropy(void* lv, void* target_tensor, int32_t batch_size);
void*   aiml_tensor_weighted_cross_entropy(void* lv, void* target_tensor, void* weight_tensor, int32_t batch_size);

// ── Elementwise unary (additional) ──────────────────────────────────────
void*   aiml_tensor_abs(void* tv);
void*   aiml_tensor_sign(void* tv);
void*   aiml_tensor_step(void* tv);

// ── Argmax / topk ───────────────────────────────────────────────────────
int32_t aiml_tensor_argmax_scalar(void* tv);
void*   aiml_tensor_argmax(void* tv, int32_t dim);

// ── Autograd ────────────────────────────────────────────────────────────
void    aiml_tensor_set_requires_grad(void* tv, int32_t flag);
int32_t aiml_tensor_requires_grad(void* tv);
void*   aiml_tensor_grad(void* tv);
void    aiml_tensor_zero_grad(void* tv);
void    aiml_tensor_begin_graph(void);
void    aiml_tensor_backward(void* lv);
void    aiml_tensor_thread_cleanup(void);  // free ALL thread-local tensors; call in worker threads before exit
void    aiml_tensor_no_grad_begin(void);
void    aiml_tensor_no_grad_end(void);

// ── Optimizer ───────────────────────────────────────────────────────────
void    aiml_tensor_adam_step(void* pv, void* mv, void* vv, float32_t lr, float32_t beta1, float32_t beta2, float32_t eps, int32_t step);
void    aiml_tensor_adam_step_with_grad(void* pv, void* mv, void* vv, void* gv, float32_t lr, float32_t beta1, float32_t beta2, float32_t eps, int32_t step);

// ── Concat ────────────────────────────────────────────────────────────
void*   aiml_tensor_concat(void* av, void* bv, int32_t dim);

// ── Causal Mask (cached — same seq_len reuses same tensor) ──────────
void*   aiml_tensor_causal_mask(int32_t seq_len);

// ── Bulk conversion ─────────────────────────────────────────────────
void*   aiml_tensor_from_int_list(const int32_t* ids, int32_t count);
void*   aiml_tensor_from_int_list_batch(const int32_t* ids, int32_t batch, int32_t seq);

// ── Persistence (via AionDB Kv blob, auto-cached store) ─────────────────
// store_name: KV store name (opened/cached internally via singleton)
// key: tensor name within the store
void    aiml_tensor_save(void* tv, const char* store_name, const char* key);
void*   aiml_tensor_load(const char* store_name, const char* key);
void    aiml_tensor_kv_evict(const char* store_name);  // evict tensor store from RAM, keep WAL
// bind: zero-copy — tensor.data points directly into DB blob.
// If key exists, loads it; otherwise creates zeroed blob.
// adam_step modifies DB memory directly. save() becomes NOOP.
void*   aiml_tensor_bind(const char* store_name, const char* key,
                          const int32_t* shape, int32_t ndim);

// ── Fused Multi-Head Attention ─────────────────────────────────────────
void*   aiml_tensor_fused_mha(void* xv, void* wqv, void* wkv, void* wvv, void* wov, int32_t n_heads, int32_t embed_dim);

// ── Utility ─────────────────────────────────────────────────────────────
void    aiml_tensor_print(void* tv, const char* label);
void    aiml_tensor_fill(void* tv, float32_t val);
char*   aiml_tensor_sha256(void* tv);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* Entry points of tensor_runtime.cpp that compiled AIML code calls by name. */
void* aiml_tensor_grad_view(void* tv);
void aiml_tensor_add_inplace(void* dstv, void* srcv);
void aiml_tensor_scale_inplace(void* tv, float32_t s);
float32_t aiml_tensor_l2_norm_sq(void* tv);
float32_t aiml_compute_clip_scale(float32_t norm_sq, float32_t clip_norm);
#ifdef __cplusplus
}
#endif

