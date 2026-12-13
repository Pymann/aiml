// tensor_runtime.cpp — AIML Tensor Runtime
// Schicht 1: Lifecycle, Shape, Views
// Schicht 2: Elementwise, Matmul (OpenBLAS), Reduction, Activations, Composite
// Schicht 3: Autograd (Compute-Graph + Backward) — added in Chunk 2

#include <array>
#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "db_runtime.h"
#include "tensor_runtime.h"
#include <cblas.h>
#include <cstdlib>
#include <cstdint>
#include <cstddef>
#include <cmath>
#include <cfloat>
#include <cassert>
#include <vector>
#include <algorithm>
#include <unordered_set>
#include <unordered_map>
#include <openssl/evp.h>
#include <sys/mman.h>
#include <unistd.h>
#include "checked_alloc.h"

// ═══════════════════════════════════════════════════════════════════════════
// Internal struct
// ═══════════════════════════════════════════════════════════════════════════

namespace {
struct AimlTensor {
    float32_t* data;
    int32_t*   shape;
    int32_t    ndim;
    int32_t    size;           // product of shape dims
    int32_t    requires_grad;
    float32_t* grad;           // same size as data, or nullptr
    int32_t    grad_node_id;   // index in compute graph, -1 = leaf/no-grad
    int32_t    owns_data;      // 1 = we own data, 0 = view (reshape/slice)
    int32_t    is_param;       // 1 = weight/persistent tensor, survives begin_graph
    int32_t    alloc_epoch;    // g_graph_epoch at allocation time
    int32_t    keep;           // 1 = never collected by begin_graph (spec/50 §14.1, tensor.keep)
};

// ═══════════════════════════════════════════════════════════════════════════
// Autograd — Compute Graph (global singleton)
// ═══════════════════════════════════════════════════════════════════════════

enum class OpType : int32_t {
    OP_ADD, OP_SUB, OP_MUL, OP_MUL_SCALAR, OP_MATMUL,
    OP_RELU, OP_GELU, OP_TANH, OP_SOFTMAX, OP_EXP, OP_LOG,
    OP_LAYER_NORM, OP_EMBEDDING_LOOKUP, OP_CROSS_ENTROPY,
    OP_SUM, OP_MEAN, OP_NEG, OP_CONCAT, OP_FUSED_MHA,
    OP_SLICE,
    OP_WEIGHTED_CROSS_ENTROPY,
    OP_ABS,
    OP_RESHAPE,
    OP_TRANSPOSE,
    OP_COUNT  // sentinel — must be last
};

struct GradNode {
    OpType       op;
    std::array<AimlTensor*, 5> inputs;  // fused_mha needs 5: x, wq, wk, wv, wo
    int32_t          n_inputs;
    AimlTensor*  output;
    float32_t        scalar_arg;   // mul_scalar: the scalar
    int32_t          int_arg;      // sum/mean: dim; embedding: seq_len; cross_entropy: batch
    int32_t*         int_data;     // embedding: ids copy; cross_entropy: targets copy
};

// Each thread gets its own autograd graph, no-grad flag, and tensor registry.
// This enables parallel training: workers run forward+backward on separate threads
// without corrupting each other's graphs or leaking intermediates across threads.
static thread_local std::vector<GradNode> g_graph;
static thread_local bool g_no_grad = false;

// ── Per-thread tensor lifecycle tracking ─────────────────────────────────
static thread_local std::unordered_set<AimlTensor*> g_all_tensors;
static thread_local std::vector<AimlTensor*> g_pending_free;
static thread_local int32_t g_graph_epoch = 0;

// ── MHA scratch buffers (forward-declared here so thread_cleanup can free them)
// Defined/used in the Fused MHA section below.
static thread_local float32_t* g_mha_Q       = nullptr;
static thread_local float32_t* g_mha_K       = nullptr;
static thread_local float32_t* g_mha_V       = nullptr;
static thread_local float32_t* g_mha_scores  = nullptr;
static thread_local float32_t* g_mha_attn    = nullptr;
static thread_local float32_t* g_mha_cat     = nullptr;
static thread_local int32_t    g_mha_max_seq   = 0;
static thread_local int32_t    g_mha_max_embed = 0;

// ── Arena allocator for ephemeral tensor data ────────────────────────────
// One big malloc at init. Bump-pointer allocation, instant reset per window.
// Only used for intermediate tensor .data (is_param=0, owns_data=1).
// Param tensors (weights, adam states) still use malloc for stable lifetime.
struct TensorArena {
    float32_t*  base;        // one big allocation (mmap'd anonymous region)
    size_t  capacity;    // total usable floats
    size_t  offset;      // next free float index (bump pointer)
    size_t  peak;        // high-water mark for diagnostics
    size_t  mmap_bytes;  // exact byte count passed to mmap (page-aligned), needed for munmap
    bool    active;      // false until first init
};
static thread_local TensorArena g_arena = {nullptr, 0, 0, 0, 0, false};

static void arena_init(size_t megabytes) {
    if (g_arena.base != nullptr) {
        static_cast<void>(munmap(g_arena.base, g_arena.mmap_bytes));
        g_arena.base = nullptr;
        g_arena.mmap_bytes = 0;
    }
    const size_t n_floats = (megabytes * 1024 * 1024) / sizeof(float);
    const size_t n_bytes  = n_floats * sizeof(float);
    intptr_t   page     = sysconf(_SC_PAGESIZE);
    if (page <= 0) { page = 4096; }
    const size_t mmap_bytes = (n_bytes + static_cast<size_t>(page) - 1) & ~(static_cast<size_t>(page) - 1);
    void* const p = mmap(nullptr, mmap_bytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        aiml::rt::err_print("[ARENA] FATAL: mmap failed for %zuMB arena\n", megabytes);
        g_arena.base = nullptr;
        g_arena.active = false;
    } else {
        g_arena.base = static_cast<float*>(p);
        g_arena.capacity = n_floats;
        g_arena.offset = 0;
        g_arena.peak = 0;
        g_arena.mmap_bytes = mmap_bytes;
        g_arena.active = true;
        aiml::rt::err_print("[ARENA] initialized: %zuMB (%zu floats, mmap=%zu bytes)\n",
                megabytes, n_floats, mmap_bytes);
    }
}

// Bump-allocate from arena. Returns nullptr if arena not active or no space.
static float32_t* arena_alloc(size_t n_floats, bool zero) {
    float32_t* ret_val{};
    if (!g_arena.active) {
        ret_val = nullptr;
    } else {
        // Larger than the whole arena: malloc fallback.  Also keeps the rounding below
        // and n_floats * sizeof(float) from wrapping.
        if (n_floats > g_arena.capacity) {
            ret_val = nullptr;
        } else {
            // Align to 16 floats (64 bytes) for SIMD/cache-line alignment
            const size_t aligned = (n_floats + 15) & ~static_cast<size_t>(15);
            // fallback to malloc
            if (g_arena.offset + aligned > g_arena.capacity) {
                ret_val = nullptr;
            } else {
                float32_t* const ptr = &g_arena.base[g_arena.offset];
                g_arena.offset += aligned;
                if (g_arena.offset > g_arena.peak) { g_arena.peak = g_arena.offset; }
                if (zero) { aiml::rt::mem_fill(ptr, 0, n_floats * sizeof(float)); }
                ret_val = ptr;
            }
        }
    }
    return ret_val;
}

// Reset arena — instant free of all ephemeral data
static void arena_reset() {
    g_arena.offset = 0;
}
}  // namespace

// Free arena — release memory back to OS (call at worker thread end).
// Uses munmap so pages are returned to the kernel immediately, bypassing
// glibc's malloc heap retention.
void aiml_tensor_arena_free() {
    if (g_arena.base != nullptr) {
        static_cast<void>(munmap(g_arena.base, g_arena.mmap_bytes));
        g_arena.base = nullptr;
        g_arena.capacity = 0;
        g_arena.offset = 0;
        g_arena.peak = 0;
        g_arena.mmap_bytes = 0;
        g_arena.active = false;
    }
}

// Check if pointer is inside arena
namespace {
static bool arena_owns(const float32_t* ptr) {
    bool ret_val = false;
    if (g_arena.active && ptr != nullptr) {
        ret_val = ptr >= g_arena.base && ptr < &g_arena.base[g_arena.capacity];
    }
    return ret_val;
}

// ── Struct pool for AimlTensor headers ───────────────────────────────────
// Avoids malloc/free for the small (80-byte) AimlTensor structs.
// MUST be thread_local: concurrent worker threads call struct_alloc/struct_free
// simultaneously; a shared pool causes two threads to pop the same pointer → two
// AimlTensor objects aliasing the same struct → heap corruption → SIGABRT.
// Wrapped in an RAII holder so the pooled (logically-dead) structs are actually free()'d at thread
// exit — otherwise the pool's contents show as "definitely lost" under valgrind (the pooled struct's
// data/shape/grad were already freed by aiml_tensor_free before pooling; only the shell is retained).
struct AimlStructPool {
    AimlStructPool() = default;
    AimlStructPool(const AimlStructPool&) = delete;
    AimlStructPool& operator=(const AimlStructPool&) = delete;
    AimlStructPool(AimlStructPool&&) = delete;
    AimlStructPool& operator=(AimlStructPool&&) = delete;
    std::vector<AimlTensor*> pool;
    ~AimlStructPool() { for (auto* p : pool) { aiml::rt::mem_release(p); } pool.clear(); }
};
static thread_local AimlStructPool g_struct_pool_holder;

static AimlTensor* struct_alloc() {
    auto& g_struct_pool = g_struct_pool_holder.pool;
    AimlTensor* ret_val{};
    if (!g_struct_pool.empty()) {
        auto* const t = g_struct_pool.back();
        g_struct_pool.pop_back();
        ret_val = t;
    } else {
        ret_val = static_cast<AimlTensor*>(aiml::rt::mem_alloc(sizeof(AimlTensor)));
    }
    return ret_val;
}

static void struct_free(AimlTensor* t) {
    static constexpr int32_t STRUCT_POOL_MAX = 256;
    auto& g_struct_pool = g_struct_pool_holder.pool;
    if (static_cast<int>(g_struct_pool.size()) < STRUCT_POOL_MAX) {
        g_struct_pool.push_back(t);
    } else {
        aiml::rt::mem_release(t);
    }
}
}  // namespace

// Null-check macro for tensor inputs — prints diagnostic and returns fallback
#define TENSOR_NULL_CHECK(ptr, fname, argname, fallback) \
    if (!(ptr)) { \
        aiml::rt::err_print("[AIML] FATAL: %s: %s is NULL\n", (fname), (argname)); \
        return (fallback); \
    }

// ═══════════════════════════════════════════════════════════════════════════
// Helpers
// ═══════════════════════════════════════════════════════════════════════════

namespace {
static int32_t compute_size(const int32_t* shape, int32_t ndim) {
    int64_t s = 1;
    for (int32_t i = 0; i < ndim; i++) {
        if (shape[i] <= 0) { return 0; }
        s *= static_cast<int64_t>(shape[i]);
        if (s > static_cast<int64_t>(INT32_MAX)) { return -1; }  // overflow
    }
    return static_cast<int>(s);
}

// is_param_hint: 0 = ephemeral (try arena), 1 = persistent (always malloc)
static AimlTensor* alloc_tensor(const int32_t* shape, int32_t ndim, bool zero = true, int32_t is_param_hint = 0) {
    auto* const t = struct_alloc();
    if (t == nullptr) { aiml::rt::err_print("[AIML] FATAL: alloc_tensor: struct alloc failed\n"); return nullptr; }
    t->keep = 0;               // spec/50 §14.1: opt-in, set by tensor.keep
    t->ndim = ndim;
    t->shape = static_cast<int*>(aiml::rt::mem_alloc(ndim * sizeof(int)));
    aiml::rt::mem_copy(t->shape, shape, ndim * sizeof(int));
    t->size = compute_size(shape, ndim);
    if (t->size <= 0) {
        aiml::rt::err_print("[AIML] FATAL: alloc_tensor: invalid size %d (shape=[", t->size);
        for (int32_t i = 0; i < ndim; i++) { aiml::rt::err_print("%s%d", i != 0?",":"", shape[i]); }
        aiml::rt::err_print("])\n");
        aiml::rt::mem_release(t->shape);
        struct_free(t);
        return nullptr;
    }
    const int32_t n = t->size;
    // Ephemeral tensors: try arena first, fallback to malloc
    t->data = nullptr;
    if (is_param_hint == 0) {
        t->data = arena_alloc(n, zero);
    }
    if (t->data != nullptr) {
        t->owns_data = 0;  // arena owns the memory, don't free individually
    } else {
        // Persistent tensor or arena full: use malloc
        if (zero) {
            t->data = static_cast<float*>(aiml::rt::mem_alloc_zeroed(n, sizeof(float)));
        }
        else {
            t->data = static_cast<float*>(aiml::rt::mem_alloc(n * sizeof(float)));
        }
        t->owns_data = 1;
        if (t->data == nullptr) {
            aiml::rt::err_print("[AIML] FATAL: alloc_tensor: malloc failed for %d floats (%zu bytes)\n",
                    t->size, static_cast<size_t>(t->size) * sizeof(float));
            aiml::rt::mem_release(t->shape);
            struct_free(t);
            return nullptr;
        }
    }
    t->requires_grad = 0;
    t->grad = nullptr;
    t->grad_node_id = -1;
    t->is_param = is_param_hint;
    t->alloc_epoch = g_graph_epoch;
    g_all_tensors.insert(t);
    return t;
}

static bool needs_grad(const AimlTensor* a, const AimlTensor* b = nullptr) {
    bool ret_val{};
    if (g_no_grad) {
        ret_val = false;
    } else {
        if (a != nullptr && a->requires_grad != 0) {
            ret_val = true;
        } else {
            if (b != nullptr && b->requires_grad != 0) {
                ret_val = true;
            } else {
                ret_val = false;
            }
        }
    }
    return ret_val;
}

static void record_node(OpType op, AimlTensor* out, AimlTensor* a, AimlTensor* b = nullptr,
                         float32_t scalar = 0.0F, int32_t intarg = 0, int32_t* intdata = nullptr) {
    GradNode node;
    node.op = op;
    node.inputs[0] = a;
    node.inputs[1] = b;
    node.inputs[2] = nullptr;
    node.inputs[3] = nullptr;
    node.inputs[4] = nullptr;
    node.n_inputs = b != nullptr ? 2 : 1;
    node.output = out;
    node.scalar_arg = scalar;
    node.int_arg = intarg;
    node.int_data = intdata;
    out->grad_node_id = static_cast<int>(g_graph.size());
    out->is_param = 0;  // operation output = ephemeral intermediate
    g_graph.push_back(node);
}

static void ensure_grad(AimlTensor* t) {
    if (t->grad == nullptr) {
        t->grad = static_cast<float*>(aiml::rt::mem_alloc_zeroed(t->size, sizeof(float)));
    }
}

static void accum_grad(AimlTensor* t, const float32_t* g, int32_t n) {
    ensure_grad(t);
    for (int32_t i = 0; i < n; i++) { t->grad[i] += g[i]; }
}
}  // namespace

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 1: Lifecycle
// ═══════════════════════════════════════════════════════════════════════════

void aiml_tensor_arena_init(int32_t megabytes) {
    arena_init(static_cast<size_t>(megabytes));
}

void* aiml_tensor_zeros(const int32_t* shape, int32_t ndim) {
    auto* const t = alloc_tensor(shape, ndim, true, /*is_param_hint=*/1);
    return t;
}

void* aiml_tensor_ones(const int32_t* shape, int32_t ndim) {
    auto* const t = alloc_tensor(shape, ndim, false, /*is_param_hint=*/1);
    for (int32_t i = 0; i < t->size; i++) { t->data[i] = 1.0F; }
    return t;
}

// ── Reproducible randomness (spec/50 §15) ───────────────────────────────────────────────────
// rand()/RAND_MAX differ between platforms and C libraries (RAND_MAX is 32767 on some), so a
// run could never be repeated across processes or machines and callers built their own LCG.
// This is a fixed splitmix64: same seed, same numbers, everywhere.  The state is per thread, so
// one thread's draws cannot shift another's.  aiml_tensor_seed(n) sets it; the default start is
// a constant, which makes an unseeded program reproducible too.
namespace {
static thread_local uint64_t g_tensor_rng = 0x9E3779B97F4A7C15ULL;
}  // namespace

// spec/50 §14.1: mark a tensor as the caller's own — begin_graph never collects it.  For index
// and constant tensors built once before a training loop.  Idempotent; a weight does not need it
// (requires_grad already protects those).
void aiml_tensor_keep(void* tv) {
    if (auto* const t = static_cast<AimlTensor*>(tv); t != nullptr) { t->keep = 1; }
}

void aiml_tensor_seed(int64_t seed) {
    g_tensor_rng = static_cast<uint64_t>(seed) + 0x9E3779B97F4A7C15ULL;
}

// splitmix64 → the 24 high bits as a float in [0, 1)
namespace {
static float32_t tensor_rand_unit(void) {
    g_tensor_rng += 0x9E3779B97F4A7C15ULL;
    uint64_t z = g_tensor_rng;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z = z ^ (z >> 31);
    return static_cast<float>((z >> 40)) / 16777216.0F;       // 2^24
}
}  // namespace

void* aiml_tensor_randn(const int32_t* shape, int32_t ndim, float32_t mean, float32_t stddev) {
    auto* const t = alloc_tensor(shape, ndim, false, /*is_param_hint=*/1);
    // Box-Muller transform
    for (int32_t i = 0; i < t->size; i += 2) {
        float32_t u1 = tensor_rand_unit();
        const float32_t u2 = tensor_rand_unit();
        if (u1 < 1e-10F) { u1 = 1e-10F; }
        const float32_t z0 = sqrtf(-2.0F * logf(u1)) * cosf(2.0F * static_cast<float>(M_PI) * u2);
        const float32_t z1 = sqrtf(-2.0F * logf(u1)) * sinf(2.0F * static_cast<float>(M_PI) * u2);
        t->data[i] = mean + stddev * z0;
        if (i + 1 < t->size) { t->data[i + 1] = mean + stddev * z1; }
    }
    return t;
}

void* aiml_tensor_from_data(const float32_t* data, const int32_t* shape, int32_t ndim) {
    auto* const t = alloc_tensor(shape, ndim, false, /*is_param_hint=*/1);
    aiml::rt::mem_copy(t->data, data, t->size * sizeof(float));
    return t;
}

void* aiml_tensor_clone(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const c = alloc_tensor(t->shape, t->ndim, false, /*is_param_hint=*/t->is_param);
    aiml::rt::mem_copy(c->data, t->data, t->size * sizeof(float));
    c->requires_grad = t->requires_grad;
    return c;
}

// In-place: target[i] += src[i] * scale  (no allocation)
void aiml_tensor_fma_inplace(void* tv, void* sv, float32_t scale) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const s = static_cast<AimlTensor*>(sv);
    const int32_t n = std::min(t->size, s->size);
    for (int32_t i = 0; i < n; i++) { t->data[i] += s->data[i] * scale; }
}

// In-place: target[i] += src[i]^2 * scale  (no allocation)
void aiml_tensor_fma_sq_inplace(void* tv, void* sv, float32_t scale) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const s = static_cast<AimlTensor*>(sv);
    const int32_t n = std::min(t->size, s->size);
    for (int32_t i = 0; i < n; i++) { t->data[i] += s->data[i] * s->data[i] * scale; }
}

// In-place: target[i] += |src[i]| * scale  (no allocation)
void aiml_tensor_fma_abs_inplace(void* tv, void* sv, float32_t scale) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const s = static_cast<AimlTensor*>(sv);
    const int32_t n = std::min(t->size, s->size);
    for (int32_t i = 0; i < n; i++) { t->data[i] += fabsf(s->data[i]) * scale; }
}

extern "C" void* aiml_tensor_grad_view(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const v = struct_alloc();
    aiml::rt::mem_fill(v, 0, sizeof(AimlTensor));
    v->data          = t->data;                              // shared, no memcpy
    v->ndim          = t->ndim;
    v->size          = t->size;
    v->shape         = static_cast<int*>(aiml::rt::mem_alloc(t->ndim * sizeof(int))); // own shape copy
    aiml::rt::mem_copy(v->shape, t->shape, t->ndim * sizeof(int));
    v->owns_data     = 0;                                    // do NOT free data
    v->requires_grad = 1;
    v->is_param      = 1;                                    // survives begin_graph
    v->grad          = static_cast<float*>(aiml::rt::mem_alloc_zeroed(t->size, sizeof(float)));
    v->grad_node_id  = -1;
    v->alloc_epoch   = g_graph_epoch;
    g_all_tensors.insert(v);
    return v;
}

void aiml_tensor_free(void* tv) {
    if (tv != nullptr) {
        auto* const t = static_cast<AimlTensor*>(tv);
        g_all_tensors.erase(t);
        // Arena data is freed in bulk by arena_reset — don't free individually
        if (t->owns_data != 0 && t->data != nullptr && !arena_owns(t->data)) { aiml::rt::mem_release(t->data); }
        if (t->shape != nullptr) { aiml::rt::mem_release(t->shape); }
        if (t->grad != nullptr && !arena_owns(t->grad)) { aiml::rt::mem_release(t->grad); }
        struct_free(t);
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 1: Scalar access
// ═══════════════════════════════════════════════════════════════════════════

float32_t aiml_tensor_get_flat(void* tv, int32_t idx) {
    auto* const t = static_cast<AimlTensor*>(tv);
    float32_t ret_val = 0.0F;
    if (!(idx < 0) && !(idx >= t->size)) {
        ret_val = t->data[idx];
    }
    return ret_val;
}

void aiml_tensor_set_flat(void* tv, int32_t idx, float32_t val) {
    auto* const t = static_cast<AimlTensor*>(tv);
    if (idx >= 0 && idx < t->size) { t->data[idx] = val; }
}

float32_t aiml_tensor_item(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    return (t != nullptr && t->size > 0) ? t->data[0] : 0.0F;
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 1: Shape / metadata
// ═══════════════════════════════════════════════════════════════════════════

int32_t aiml_tensor_shape(void* tv, int32_t dim) {
    auto* const t = static_cast<AimlTensor*>(tv);
    int32_t ret_val = 0;
    if (!(dim < 0) && !(dim >= t->ndim)) {
        ret_val = t->shape[dim];
    }
    return ret_val;
}

int32_t aiml_tensor_ndim(void* tv) {
    return (static_cast<AimlTensor*>(tv))->ndim;
}

int32_t aiml_tensor_size(void* tv) {
    return (static_cast<AimlTensor*>(tv))->size;
}

float32_t* aiml_tensor_data_ptr(void* tv) {
    return (static_cast<AimlTensor*>(tv))->data;
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 1: View operations
// ═══════════════════════════════════════════════════════════════════════════

void* aiml_tensor_reshape(void* tv, const int32_t* shape, int32_t ndim) {
    auto* const src = static_cast<AimlTensor*>(tv);
    const int32_t new_size = compute_size(shape, ndim);
    void* ret_val{};
    if (new_size != src->size) {
        aiml::rt::err_print("tensor.reshape: size mismatch %d vs %d\n", src->size, new_size);
        ret_val = tv;
    } else {
        auto* const t = static_cast<AimlTensor*>(aiml_xmalloc(sizeof(AimlTensor)));
        t->data = src->data;  // shared!
        t->ndim = ndim;
        t->shape = static_cast<int*>(aiml::rt::mem_alloc(ndim * sizeof(int)));
        aiml::rt::mem_copy(t->shape, shape, ndim * sizeof(int));
        t->size = new_size;
        t->requires_grad = src->requires_grad;
        t->grad = nullptr;
        t->grad_node_id = -1;
        t->owns_data = 0;  // view — does not own data
        t->is_param = 0;   // reshape view = ephemeral
        t->alloc_epoch = g_graph_epoch;
        g_all_tensors.insert(t);
        // Autograd: reshape is a no-op on data; grad flows through unchanged
        // (only the shape header differs).  backward_reshape just adds the
        // output's grad data into src->grad — element count is identical.
        if (needs_grad(src)) {
            record_node(OpType::OP_RESHAPE, t, src);
        }
        ret_val = t;
    }
    return ret_val;
}

// Index map of a transpose that swaps dims d0 and d1: calls fn(src_flat, out_flat)
// once per element.  Swapping two dims is its own inverse, so backward_transpose
// walks the same map in the other direction (spec/50 §14.2).
namespace {
template <typename Fn>
static void transpose_for_each(const int32_t* src_shape, int32_t ndim, int32_t d0, int32_t d1, Fn fn) {
    if (ndim == 2 && d0 != d1) {
        const int32_t rows = src_shape[0];
        const int32_t cols = src_shape[1];
        for (int32_t r = 0; r < rows; r++) {
            for (int32_t c = 0; c < cols; c++) { fn(r * cols + c, c * rows + r); }
        }
    } else {
        std::vector<int32_t> out_shape(src_shape, src_shape + ndim);
        out_shape[d0] = src_shape[d1];
        out_shape[d1] = src_shape[d0];
        std::vector<int32_t> src_strides(ndim);
        std::vector<int32_t> out_strides(ndim);
        src_strides[ndim - 1] = 1;
        out_strides[ndim - 1] = 1;
        for (int32_t i = ndim - 2; i >= 0; i--) {
            src_strides[i] = src_strides[i + 1] * src_shape[i + 1];
            out_strides[i] = out_strides[i + 1] * out_shape[i + 1];
        }
        // Output dim i reads source dim perm[i]; with d0/d1 swapped the source
        // stride of output dim i is src_strides[perm[i]].
        std::vector<int32_t> perm(ndim);
        for (int32_t i = 0; i < ndim; i++) { perm[i] = i; }
        std::swap(perm[d0], perm[d1]);
        const int32_t size = compute_size(src_shape, ndim);
        std::vector<int32_t> idx(ndim);
        for (int32_t flat = 0; flat < size; flat++) {
            int32_t remaining = flat;
            for (int32_t i = 0; i < ndim; i++) {
                idx[i] = remaining / src_strides[i];
                remaining %= src_strides[i];
            }
            int32_t out_flat = 0;
            for (int32_t i = 0; i < ndim; i++) { out_flat += idx[perm[i]] * out_strides[i]; }
            fn(flat, out_flat);
        }
    }
}

// Copy of src that stays on the autograd graph: identity backward (OP_RESHAPE
// adds the output grad element-wise into src->grad).  Used where transpose has
// nothing to permute, so the result is never cut off from the graph.
static AimlTensor* tracked_copy(AimlTensor* src) {
    auto* const out = alloc_tensor(src->shape, src->ndim, false);
    out->is_param = 0;
    aiml::rt::mem_copy(out->data, src->data, src->size * sizeof(float));
    if (needs_grad(src)) {
        out->requires_grad = 1;
        record_node(OpType::OP_RESHAPE, out, src);
    }
    return out;
}
}  // namespace

void* aiml_tensor_transpose(void* tv, int32_t d0, int32_t d1) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.transpose", "input", nullptr);
    auto* const src = static_cast<AimlTensor*>(tv);
    void* ret_val{};
    if (src->ndim >= 1 && (d0 < 0 || d0 >= src->ndim || d1 < 0 || d1 >= src->ndim)) {
        aiml::rt::err_print("tensor.transpose: dims %d, %d out of range for ndim %d\n", d0, d1, src->ndim);
        ret_val = tracked_copy(src);
    } else if (src->ndim < 2 || d0 == d1) {
        // Nothing to permute: same values, same shape, still on the graph.
        ret_val = tracked_copy(src);
    } else {
        auto* const out = alloc_tensor(src->shape, src->ndim, false);
        out->is_param = 0;  // transpose output = ephemeral
        out->shape[d0] = src->shape[d1];
        out->shape[d1] = src->shape[d0];
        const float32_t* const sd = src->data;
        float32_t* const od = out->data;
        transpose_for_each(src->shape, src->ndim, d0, d1,
                           [sd, od](int32_t s, int32_t o) { od[o] = sd[s]; });
        // Autograd (spec/50 §14.2): without this node a weight that reaches the
        // loss only through a transpose (tied output layer: logits = h @ embᵀ)
        // never receives a gradient.
        if (needs_grad(src)) {
            out->requires_grad = 1;
            record_node(OpType::OP_TRANSPOSE, out, src, nullptr, static_cast<float>(d1), d0);
        }
        ret_val = out;
    }
    return ret_val;
}

void* aiml_tensor_slice(void* tv, int32_t dim, int32_t start, int32_t end) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.slice", "input", nullptr);
    auto* const src = static_cast<AimlTensor*>(tv);
    void* ret_val{};
    if (dim < 0 || dim >= src->ndim) {
        ret_val = aiml_tensor_clone(tv);
    } else {
        if (start < 0) { start = 0; }
        if (end > src->shape[dim]) { end = src->shape[dim]; }
        int32_t slice_len = end - start;
        if (slice_len <= 0) { slice_len = 1; }

        // Build output shape
        std::vector<int> out_shape(src->ndim);
        for (int32_t i = 0; i < src->ndim; i++) { out_shape[i] = src->shape[i]; }
        out_shape[dim] = slice_len;

        auto* const out = alloc_tensor(out_shape.data(), src->ndim, false);
        out->is_param = 0;  // slice output = ephemeral

        // Compute strides
        int32_t outer = 1;
        int32_t inner = 1;
        for (int32_t i = 0; i < dim; i++) { outer *= src->shape[i]; }
        for (int32_t i = dim + 1; i < src->ndim; i++) { inner *= src->shape[i]; }

        for (int32_t o = 0; o < outer; o++) {
            for (int32_t s = 0; s < slice_len; s++) {
                aiml::rt::mem_copy(&out->data[(o * slice_len + s) * inner],
                       &src->data[(o * src->shape[dim] + start + s) * inner],
                       inner * sizeof(float));
            }
        }
        if (needs_grad(src)) {
            out->requires_grad = 1;
            // int_arg = dim, scalar_arg = start (to recover offset in backward)
            record_node(OpType::OP_SLICE, out, src, nullptr, static_cast<float>(start), dim);
        }
        ret_val = out;
    }
    return ret_val;
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 2: Elementwise ops
// ═══════════════════════════════════════════════════════════════════════════

void* aiml_tensor_add(void* av, void* bv) {
    TENSOR_NULL_CHECK(av != nullptr, "tensor.add", "a", nullptr);
    TENSOR_NULL_CHECK(bv != nullptr, "tensor.add", "b", nullptr);
    auto* const a = static_cast<AimlTensor*>(av);
    auto* const b = static_cast<AimlTensor*>(bv);
    auto* const out = alloc_tensor(a->shape, a->ndim, false);
    for (int32_t i = 0; i < out->size; i++) { out->data[i] = a->data[i % a->size] + b->data[i % b->size]; }
    if (needs_grad(a, b)) {
        out->requires_grad = 1;
        record_node(OpType::OP_ADD, out, a, b);
    }
    return out;
}

void* aiml_tensor_sub(void* av, void* bv) {
    TENSOR_NULL_CHECK(av != nullptr, "tensor.sub", "a", nullptr);
    TENSOR_NULL_CHECK(bv != nullptr, "tensor.sub", "b", nullptr);
    auto* const a = static_cast<AimlTensor*>(av);
    auto* const b = static_cast<AimlTensor*>(bv);
    auto* const out = alloc_tensor(a->shape, a->ndim, false);
    for (int32_t i = 0; i < out->size; i++) { out->data[i] = a->data[i % a->size] - b->data[i % b->size]; }
    if (needs_grad(a, b)) {
        out->requires_grad = 1;
        record_node(OpType::OP_SUB, out, a, b);
    }
    return out;
}

void* aiml_tensor_mul(void* av, void* bv) {
    TENSOR_NULL_CHECK(av != nullptr, "tensor.mul", "a", nullptr);
    TENSOR_NULL_CHECK(bv != nullptr, "tensor.mul", "b", nullptr);
    auto* const a = static_cast<AimlTensor*>(av);
    auto* const b = static_cast<AimlTensor*>(bv);
    auto* const out = alloc_tensor(a->shape, a->ndim, false);
    for (int32_t i = 0; i < out->size; i++) { out->data[i] = a->data[i % a->size] * b->data[i % b->size]; }
    if (needs_grad(a, b)) {
        out->requires_grad = 1;
        record_node(OpType::OP_MUL, out, a, b);
    }
    return out;
}

void* aiml_tensor_div(void* av, void* bv) {
    TENSOR_NULL_CHECK(av != nullptr, "tensor.div", "a", nullptr);
    TENSOR_NULL_CHECK(bv != nullptr, "tensor.div", "b", nullptr);
    auto* const a = static_cast<AimlTensor*>(av);
    auto* const b = static_cast<AimlTensor*>(bv);
    auto* const out = alloc_tensor(a->shape, a->ndim, false);
    for (int32_t i = 0; i < out->size; i++) { out->data[i] = a->data[i % a->size] / b->data[i % b->size]; }
    // No autograd backward for div (merge-only op, no training use)
    return out;
}

void* aiml_tensor_mul_scalar(void* tv, float32_t s) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.mul_scalar", "t", nullptr);
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim, false);
    for (int32_t i = 0; i < out->size; i++) { out->data[i] = t->data[i] * s; }
    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_MUL_SCALAR, out, t, nullptr, s);
    }
    return out;
}

void* aiml_tensor_neg(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim, false);
    for (int32_t i = 0; i < out->size; i++) { out->data[i] = -t->data[i]; }
    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_NEG, out, t);
    }
    return out;
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 2: Matmul (OpenBLAS sgemm)
// ═══════════════════════════════════════════════════════════════════════════

void* aiml_tensor_matmul(void* av, void* bv) {
    TENSOR_NULL_CHECK(av != nullptr, "tensor.matmul", "a", nullptr);
    TENSOR_NULL_CHECK(bv != nullptr, "tensor.matmul", "b", nullptr);
    auto* const a = static_cast<AimlTensor*>(av);
    auto* const b = static_cast<AimlTensor*>(bv);

    // 2D: [M x K] @ [K x N] -> [M x N]
    if (a->ndim == 2 && b->ndim == 2) {
        const int32_t M = a->shape[0];
        const int32_t K = a->shape[1];
        const int32_t N = b->shape[1];
        if (K != b->shape[0]) {
            aiml::rt::err_print("tensor.matmul: shape mismatch [%d,%d] @ [%d,%d]\n",
                    a->shape[0], a->shape[1], b->shape[0], b->shape[1]);
            return aiml_tensor_zeros(a->shape, 2);
        }
        if (M <= 0 || K <= 0 || N <= 0) {
            aiml::rt::err_print("[AIML] FATAL: tensor.matmul: zero dim M=%d K=%d N=%d\n", M, K, N);
            return nullptr;
        }
        if (a->data == nullptr || b->data == nullptr) {
            aiml::rt::err_print("[AIML] FATAL: tensor.matmul: null data a=%p b=%p\n", static_cast<void*>(a->data), static_cast<void*>(b->data));
            return nullptr;
        }
        std::array<int32_t, 2> out_shape = {M, N};
        auto* const out = alloc_tensor(out_shape.data(), 2, false);
        if (out == nullptr || out->data == nullptr) {
            aiml::rt::err_print("[AIML] FATAL: tensor.matmul: output alloc failed for [%d,%d]\n", M, N);
            return nullptr;
        }
        // C = alpha * A * B + beta * C
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                    M, N, K, 1.0F,
                    a->data, K,    // A: M x K, lda = K
                    b->data, N,    // B: K x N, ldb = N
                    0.0F,
                    out->data, N); // C: M x N, ldc = N
        if (needs_grad(a, b)) {
            out->requires_grad = 1;
            record_node(OpType::OP_MATMUL, out, a, b);
        }
        return out;
    }

    // 1D dot product: [K] @ [K] -> scalar [1]
    if (a->ndim == 1 && b->ndim == 1 && a->size == b->size) {
        std::array<int32_t, 1> out_shape = {1};
        auto* const out = alloc_tensor(out_shape.data(), 1, false);
        out->data[0] = cblas_sdot(a->size, a->data, 1, b->data, 1);
        if (needs_grad(a, b)) {
            out->requires_grad = 1;
            record_node(OpType::OP_MATMUL, out, a, b);
        }
        return out;
    }

    // 3D batched: [B x M x K] @ [B x K x N] -> [B x M x N]
    if (a->ndim == 3 && b->ndim == 3 && a->shape[0] == b->shape[0]) {
        const int32_t batch = a->shape[0];
        const int32_t M = a->shape[1];
        const int32_t K = a->shape[2];
        const int32_t N = b->shape[2];
        if (batch <= 0 || M <= 0 || K <= 0 || N <= 0 || a->data == nullptr || b->data == nullptr) {
            aiml::rt::err_print("[AIML] FATAL: tensor.matmul 3D: invalid batch=%d M=%d K=%d N=%d a=%p b=%p\n",
                    batch, M, K, N, static_cast<void*>(a->data), static_cast<void*>(b->data));
            return nullptr;
        }
        std::array<int32_t, 3> out_shape = {batch, M, N};
        auto* const out = alloc_tensor(out_shape.data(), 3, false);
        if (out == nullptr || out->data == nullptr) { return nullptr; }
        for (int32_t bi = 0; bi < batch; bi++) {
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                        M, N, K, 1.0F,
                        &a->data[bi * M * K], K,
                        &b->data[bi * K * N], N,
                        0.0F,
                        &out->data[bi * M * N], N);
        }
        if (needs_grad(a, b)) {
            out->requires_grad = 1;
            record_node(OpType::OP_MATMUL, out, a, b);
        }
        return out;
    }

    // 3D x 2D broadcast: [B x M x K] @ [K x N] -> [B x M x N]
    if (a->ndim == 3 && b->ndim == 2) {
        const int32_t B = a->shape[0];
        const int32_t M = a->shape[1];
        const int32_t K = a->shape[2];
        const int32_t N = b->shape[1];
        if (K != b->shape[0]) {
            aiml::rt::err_print("tensor.matmul: shape mismatch [%d,%d,%d] @ [%d,%d]\n",
                    B, M, K, b->shape[0], N);
            return nullptr;
        }
        std::array<int32_t, 3> out_shape = {B, M, N};
        auto* const out = alloc_tensor(out_shape.data(), 3, false);
        if (out == nullptr || out->data == nullptr) { return nullptr; }
        for (int32_t bi = 0; bi < B; bi++) {
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                        M, N, K, 1.0F,
                        &a->data[bi * M * K], K,
                        b->data, N,
                        0.0F,
                        &out->data[bi * M * N], N);
        }
        if (needs_grad(a, b)) {
            out->requires_grad = 1;
            record_node(OpType::OP_MATMUL, out, a, b);
        }
        return out;
    }

    aiml::rt::err_print("tensor.matmul: unsupported ndim combo %d @ %d\n", a->ndim, b->ndim);
    return aiml_tensor_zeros(a->shape, a->ndim);
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 2: Reduction
// ═══════════════════════════════════════════════════════════════════════════

void* aiml_tensor_sum(void* tv, int32_t dim) {
    auto* const t = static_cast<AimlTensor*>(tv);

    void* ret_val{};
    if (dim == -1) {
        // Sum all elements → scalar [1]
        std::array<int32_t, 1> out_shape = {1};
        auto* const out = alloc_tensor(out_shape.data(), 1, false);
        float32_t s = 0;
        for (int32_t i = 0; i < t->size; i++) { s += t->data[i]; }
        out->data[0] = s;
        if (needs_grad(t)) {
            out->requires_grad = 1;
            record_node(OpType::OP_SUM, out, t, nullptr, 0.0F, -1);
        }
        ret_val = out;
    } else {

        if (dim < 0 || dim >= t->ndim) {
            ret_val = aiml_tensor_clone(tv);
        } else {

            // Sum along dimension
            std::vector<int> out_shape;
            for (int32_t i = 0; i < t->ndim; i++) {
                if (i != dim) { out_shape.push_back(t->shape[i]); }
            }
            if (out_shape.empty()) { out_shape.push_back(1); }

            auto* const out = alloc_tensor(out_shape.data(), static_cast<int>(out_shape.size()), true);

            int32_t outer = 1;
            int32_t inner = 1;
            for (int32_t i = 0; i < dim; i++) { outer *= t->shape[i]; }
            for (int32_t i = dim + 1; i < t->ndim; i++) { inner *= t->shape[i]; }
            const int32_t dim_size = t->shape[dim];

            for (int32_t o = 0; o < outer; o++) {
                for (int32_t d = 0; d < dim_size; d++) {
                    for (int32_t in = 0; in < inner; in++) {
                        out->data[o * inner + in] += t->data[(o * dim_size + d) * inner + in];
                    }
                }
            }
            if (needs_grad(t)) {
                out->requires_grad = 1;
                record_node(OpType::OP_SUM, out, t, nullptr, 0.0F, dim);
            }
            ret_val = out;
        }
    }
    return ret_val;
}

void* aiml_tensor_mean(void* tv, int32_t dim) {
    auto* const t = static_cast<AimlTensor*>(tv);

    void* ret_val{};
    if (dim == -1) {
        std::array<int32_t, 1> out_shape = {1};
        auto* const out = alloc_tensor(out_shape.data(), 1, false);
        float32_t s = 0;
        for (int32_t i = 0; i < t->size; i++) { s += t->data[i]; }
        out->data[0] = s / static_cast<float>(t->size);
        if (needs_grad(t)) {
            out->requires_grad = 1;
            record_node(OpType::OP_MEAN, out, t, nullptr, 0.0F, -1);
        }
        ret_val = out;
    } else {

        // Mean along dim = sum / dim_size
        void* const s = aiml_tensor_sum(tv, dim);
        auto* const st = static_cast<AimlTensor*>(s);
        const float32_t div = static_cast<float>(t->shape[dim]);
        for (int32_t i = 0; i < st->size; i++) { st->data[i] /= div; }
        // Note: for autograd, we record as MEAN (not SUM/div)
        if (needs_grad(t)) {
            // Replace the SUM grad node with MEAN
            if (st->grad_node_id >= 0 && st->grad_node_id < static_cast<int>(g_graph.size())) {
                g_graph[st->grad_node_id].op = OpType::OP_MEAN;
            }
        }
        ret_val = s;
    }
    return ret_val;
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 2: Unary math
// ═══════════════════════════════════════════════════════════════════════════

void* aiml_tensor_exp(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim, false);
    for (int32_t i = 0; i < t->size; i++) { out->data[i] = expf(t->data[i]); }
    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_EXP, out, t);
    }
    return out;
}

void* aiml_tensor_log_op(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim, false);
    for (int32_t i = 0; i < t->size; i++) { out->data[i] = logf(t->data[i] + 1e-10F); }
    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_LOG, out, t);
    }
    return out;
}

void* aiml_tensor_tanh_op(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim, false);
    for (int32_t i = 0; i < t->size; i++) { out->data[i] = tanhf(t->data[i]); }
    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_TANH, out, t);
    }
    return out;
}

void* aiml_tensor_relu(void* tv) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.relu", "t", nullptr);
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim, false);
    for (int32_t i = 0; i < t->size; i++) { out->data[i] = t->data[i] > 0.0F ? t->data[i] : 0.0F; }
    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_RELU, out, t);
    }
    return out;
}

void* aiml_tensor_gelu(void* tv) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.gelu", "t", nullptr);
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim, false);
    // GELU approximation: x * 0.5 * (1 + tanh(sqrt(2/pi) * (x + 0.044715 * x^3)))
    const float32_t c = 0.7978845608F; // sqrt(2/pi)
    for (int32_t i = 0; i < t->size; i++) {
        const float32_t x = t->data[i];
        const float32_t inner = c * (x + 0.044715F * x * x * x);
        out->data[i] = 0.5F * x * (1.0F + tanhf(inner));
    }
    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_GELU, out, t);
    }
    return out;
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 2: Composite ops
// ═══════════════════════════════════════════════════════════════════════════

void* aiml_tensor_softmax(void* tv, int32_t dim) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.softmax", "t", nullptr);
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim, false);

    if (dim == -1 || t->ndim == 1) {
        // Softmax over entire tensor / 1D
        float32_t mx = t->data[0];
        for (int32_t i = 1; i < t->size; i++) { if (t->data[i] > mx) { mx = t->data[i]; } }
        float32_t sum = 0;
        for (int32_t i = 0; i < t->size; i++) {
            out->data[i] = expf(t->data[i] - mx);
            sum += out->data[i];
        }
        for (int32_t i = 0; i < t->size; i++) { out->data[i] /= sum; }
    } else if (t->ndim == 2 && dim == 1) {
        // Softmax per row: [rows x cols], softmax along cols (dim=1)
        const int32_t rows = t->shape[0];
        const int32_t cols = t->shape[1];
        for (int32_t r = 0; r < rows; r++) {
            float32_t mx = t->data[r * cols];
            for (int32_t c = 1; c < cols; c++) {
                if (t->data[r * cols + c] > mx) { mx = t->data[r * cols + c]; }
            }
            float32_t sum = 0;
            for (int32_t c = 0; c < cols; c++) {
                out->data[r * cols + c] = expf(t->data[r * cols + c] - mx);
                sum += out->data[r * cols + c];
            }
            for (int32_t c = 0; c < cols; c++) { out->data[r * cols + c] /= sum; }
        }
    } else {
        // Fallback: treat as flat
        float32_t mx = t->data[0];
        for (int32_t i = 1; i < t->size; i++) { if (t->data[i] > mx) { mx = t->data[i]; } }
        float32_t sum = 0;
        for (int32_t i = 0; i < t->size; i++) {
            out->data[i] = expf(t->data[i] - mx);
            sum += out->data[i];
        }
        for (int32_t i = 0; i < t->size; i++) { out->data[i] /= sum; }
    }

    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_SOFTMAX, out, t, nullptr, 0.0F, dim);
    }
    return out;
}

void* aiml_tensor_layer_norm(void* tv, void* gv, void* bv, float32_t eps) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.layer_norm", "input", nullptr);
    TENSOR_NULL_CHECK(gv != nullptr, "tensor.layer_norm", "gamma", nullptr);
    TENSOR_NULL_CHECK(bv != nullptr, "tensor.layer_norm", "beta", nullptr);
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const gamma = static_cast<AimlTensor*>(gv);
    auto* const beta  = static_cast<AimlTensor*>(bv);

    auto* const out = alloc_tensor(t->shape, t->ndim, false);

    // Normalize along last dimension
    const int32_t last_dim = t->shape[t->ndim - 1];
    const int32_t batch = t->size / last_dim;

    for (int32_t b = 0; b < batch; b++) {
        float32_t* const row = &t->data[b * last_dim];
        float32_t* const orow = &out->data[b * last_dim];
        // Mean
        float32_t mean = 0;
        for (int32_t i = 0; i < last_dim; i++) { mean += row[i]; }
        mean /= static_cast<float>(last_dim);
        // Variance
        float32_t var = 0;
        for (int32_t i = 0; i < last_dim; i++) {
            const float32_t d = row[i] - mean;
            var += d * d;
        }
        var /= static_cast<float>(last_dim);
        const float32_t inv_std = 1.0F / sqrtf(fmaxf(var + eps, 0.0F));
        // Normalize + scale + shift
        for (int32_t i = 0; i < last_dim; i++) {
            const float32_t normed = (row[i] - mean) * inv_std;
            orow[i] = normed * gamma->data[i] + beta->data[i];
        }
    }

    if (needs_grad(t) || needs_grad(gamma, beta)) {
        out->requires_grad = 1;
        GradNode node;
        node.op = OpType::OP_LAYER_NORM;
        node.inputs[0] = t;
        node.inputs[1] = gamma;
        node.inputs[2] = beta;
        node.inputs[3] = nullptr;
        node.n_inputs = 3;
        node.output = out;
        node.scalar_arg = eps;
        node.int_arg = 0;
        node.int_data = nullptr;
        out->grad_node_id = static_cast<int>(g_graph.size());
        g_graph.push_back(node);
    }
    return out;
}

void* aiml_tensor_embedding_lookup(void* wv, void* id_tensor, int32_t seq_len) {
    TENSOR_NULL_CHECK(wv != nullptr, "tensor.embedding_lookup", "weights", nullptr);
    TENSOR_NULL_CHECK(id_tensor != nullptr, "tensor.embedding_lookup", "ids", nullptr);
    auto* const w = static_cast<AimlTensor*>(wv);
    auto* const ids_t = static_cast<AimlTensor*>(id_tensor);
    void* ret_val{};
    if (w->ndim != 2) {
        aiml::rt::err_print("tensor.embedding_lookup: weight must be 2D\n");
        ret_val = wv;
    } else {
        const int32_t dim = w->shape[1];

        // Batched case: ids_t is [B, S] → output [B, S, E]
        if (ids_t->ndim == 2) {
            const int32_t B = ids_t->shape[0];
            const int32_t S = ids_t->shape[1];
            std::array<int32_t, 3> out_shape = {B, S, dim};
            auto* const out = alloc_tensor(out_shape.data(), 3, false);
            const int32_t total = B * S;
            int32_t* const int_ids = static_cast<int*>(aiml_xmalloc(total * sizeof(int)));
            for (int32_t i = 0; i < total; i++) { int_ids[i] = static_cast<int>(ids_t->data[i]); }
            for (int32_t i = 0; i < total; i++) {
                const int32_t idx = int_ids[i];
                if (idx >= 0 && idx < w->shape[0]) {
                    aiml::rt::mem_copy(&out->data[i * dim], &w->data[idx * dim], dim * sizeof(float));
                }
                else {
                    aiml::rt::mem_fill(&out->data[i * dim], 0, dim * sizeof(float));
                }
            }
            if (needs_grad(w)) {
                out->requires_grad = 1;
                record_node(OpType::OP_EMBEDDING_LOOKUP, out, w, nullptr, 0.0F, total, int_ids);
            } else {
                aiml::rt::mem_release(int_ids);
            }
            ret_val = out;
        } else {

            // 1D case: ids_t is [S] → output [S, E]
            std::array<int32_t, 2> out_shape = {seq_len, dim};
            auto* const out = alloc_tensor(out_shape.data(), 2, false);
            int32_t* const int_ids = static_cast<int*>(aiml_xmalloc(seq_len * sizeof(int)));
            for (int32_t s = 0; s < seq_len; s++) { int_ids[s] = static_cast<int>(ids_t->data[s]); }
            for (int32_t s = 0; s < seq_len; s++) {
                const int32_t idx = int_ids[s];
                if (idx >= 0 && idx < w->shape[0]) {
                    aiml::rt::mem_copy(&out->data[s * dim], &w->data[idx * dim], dim * sizeof(float));
                }
                else {
                    aiml::rt::mem_fill(&out->data[s * dim], 0, dim * sizeof(float));
                }
            }
            if (needs_grad(w)) {
                out->requires_grad = 1;
                record_node(OpType::OP_EMBEDDING_LOOKUP, out, w, nullptr, 0.0F, seq_len, int_ids);
            } else {
                aiml::rt::mem_release(int_ids);
            }
            ret_val = out;
        }
    }
    return ret_val;
}

void* aiml_tensor_cross_entropy(void* lv, void* target_tensor, int32_t batch_size) {
    TENSOR_NULL_CHECK(lv != nullptr, "tensor.cross_entropy", "logits", nullptr);
    TENSOR_NULL_CHECK(target_tensor != nullptr, "tensor.cross_entropy", "targets", nullptr);
    auto* const logits = static_cast<AimlTensor*>(lv);
    auto* const tgt_t = static_cast<AimlTensor*>(target_tensor);
    // logits: [batch x num_classes], tgt_t: 1D float tensor with float-encoded target IDs
    void* ret_val{};
    if (logits->ndim != 2) {
        aiml::rt::err_print("tensor.cross_entropy: logits must be 2D\n");
        std::array<int32_t, 1> s = {1};
        ret_val = aiml_tensor_zeros(s.data(), 1);
    } else {
        const int32_t classes = logits->shape[1];
        std::array<int32_t, 1> out_shape = {1};
        auto* const out = alloc_tensor(out_shape.data(), 1, false);

        // Build int targets from float tensor data
        int32_t* const int_targets = static_cast<int*>(aiml_xmalloc(batch_size * sizeof(int)));
        for (int32_t b = 0; b < batch_size; b++) {
            int_targets[b] = static_cast<int>(tgt_t->data[b]);
        }

        float32_t total_loss = 0;
        int32_t valid_count = 0;
        for (int32_t b = 0; b < batch_size; b++) {
            const int32_t target = int_targets[b];
            if (target < 0 || target >= classes) { continue; } // ignore_index: skip masked positions
            valid_count++;
            float32_t* const row = &logits->data[b * classes];
            // Stable log-softmax
            float32_t mx = row[0];
            for (int32_t c = 1; c < classes; c++) { if (row[c] > mx) { mx = row[c]; } }
            float32_t log_sum_exp = 0;
            for (int32_t c = 0; c < classes; c++) { log_sum_exp += expf(row[c] - mx); }
            log_sum_exp = mx + logf(fmaxf(log_sum_exp, FLT_MIN));
            total_loss += -(row[target] - log_sum_exp);
        }
        out->data[0] = (valid_count > 0) ? total_loss / static_cast<float>(valid_count) : 0.0F;

        if (needs_grad(logits)) {
            out->requires_grad = 1;
            record_node(OpType::OP_CROSS_ENTROPY, out, logits, nullptr, 0.0F, batch_size, int_targets);
        } else {
            aiml::rt::mem_release(int_targets);
        }
        ret_val = out;
    }
    return ret_val;
}

void* aiml_tensor_weighted_cross_entropy(void* lv, void* target_tensor, void* weight_tensor, int32_t batch_size) {
    TENSOR_NULL_CHECK(lv != nullptr, "tensor.weighted_cross_entropy", "logits", nullptr);
    TENSOR_NULL_CHECK(target_tensor != nullptr, "tensor.weighted_cross_entropy", "targets", nullptr);
    TENSOR_NULL_CHECK(weight_tensor != nullptr, "tensor.weighted_cross_entropy", "weights", nullptr);
    auto* const logits = static_cast<AimlTensor*>(lv);
    auto* const tgt_t = static_cast<AimlTensor*>(target_tensor);
    auto* const wt = static_cast<AimlTensor*>(weight_tensor);
    void* ret_val{};
    if (logits->ndim != 2) {
        aiml::rt::err_print("tensor.weighted_cross_entropy: logits must be 2D\n");
        std::array<int32_t, 1> s = {1};
        ret_val = aiml_tensor_zeros(s.data(), 1);
    } else {
        const int32_t classes = logits->shape[1];
        std::array<int32_t, 1> out_shape = {1};
        auto* const out = alloc_tensor(out_shape.data(), 1, false);

        int32_t* const int_targets = static_cast<int*>(aiml_xmalloc(batch_size * sizeof(int)));
        for (int32_t b = 0; b < batch_size; b++) {
            int_targets[b] = static_cast<int>(tgt_t->data[b]);
        }

        float32_t total_loss = 0;
        float32_t Z = 0;
        for (int32_t b = 0; b < batch_size; b++) {
            const int32_t target = int_targets[b];
            if (target < 0 || target >= classes) { continue; }
            const float32_t w = wt->data[b];
            Z += w;
            float32_t* const row = &logits->data[b * classes];
            float32_t mx = row[0];
            for (int32_t c = 1; c < classes; c++) { if (row[c] > mx) { mx = row[c]; } }
            float32_t log_sum_exp = 0;
            for (int32_t c = 0; c < classes; c++) { log_sum_exp += expf(row[c] - mx); }
            log_sum_exp = mx + logf(fmaxf(log_sum_exp, FLT_MIN));
            total_loss += w * (-(row[target] - log_sum_exp));
        }
        out->data[0] = (Z > 0) ? total_loss / Z : 0.0F;

        if (needs_grad(logits)) {
            out->requires_grad = 1;
            record_node(OpType::OP_WEIGHTED_CROSS_ENTROPY, out, logits, wt, 0.0F, batch_size, int_targets);
        } else {
            aiml::rt::mem_release(int_targets);
        }
        ret_val = out;
    }
    return ret_val;
}

void* aiml_tensor_abs(void* tv) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.abs", "input", nullptr);
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim);
    for (int32_t i = 0; i < t->size; i++) { out->data[i] = fabsf(t->data[i]); }
    if (needs_grad(t)) {
        out->requires_grad = 1;
        record_node(OpType::OP_ABS, out, t);
    }
    return out;
}

void* aiml_tensor_sign(void* tv) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.sign", "input", nullptr);
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim);
    for (int32_t i = 0; i < t->size; i++) {
        const float32_t x = t->data[i];
        out->data[i] = (x > 0) ? 1.0F : (x < 0) ? -1.0F : 0.0F;
    }
    return out;
}

void* aiml_tensor_step(void* tv) {
    TENSOR_NULL_CHECK(tv != nullptr, "tensor.step", "input", nullptr);
    auto* const t = static_cast<AimlTensor*>(tv);
    auto* const out = alloc_tensor(t->shape, t->ndim);
    for (int32_t i = 0; i < t->size; i++) {
        const float32_t x = t->data[i];
        out->data[i] = (x > 0) ? 1.0F : (x < 0) ? 0.0F : 0.5F;
    }
    return out;
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 2: Argmax
// ═══════════════════════════════════════════════════════════════════════════

int32_t aiml_tensor_argmax_scalar(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    int32_t best = 0;
    for (int32_t i = 1; i < t->size; i++) {
        if (t->data[i] > t->data[best]) { best = i; }
    }
    return best;
}

void* aiml_tensor_argmax(void* tv, int32_t dim) {
    auto* const t = static_cast<AimlTensor*>(tv);
    if (dim == -1) {
        std::array<int32_t, 1> s = {1};
        auto* const out = alloc_tensor(s.data(), 1, false);
        out->data[0] = static_cast<float>(aiml_tensor_argmax_scalar(tv));
        return out;
    }
    // Argmax along dim — similar structure to sum
    std::vector<int> out_shape;
    for (int32_t i = 0; i < t->ndim; i++) { if (i != dim) { out_shape.push_back(t->shape[i]); } }
    if (out_shape.empty()) { out_shape.push_back(1); }

    auto* const out = alloc_tensor(out_shape.data(), static_cast<int>(out_shape.size()), false);

    int32_t outer = 1;
    int32_t inner = 1;
    for (int32_t i = 0; i < dim; i++) { outer *= t->shape[i]; }
    for (int32_t i = dim + 1; i < t->ndim; i++) { inner *= t->shape[i]; }
    const int32_t dim_size = t->shape[dim];

    for (int32_t o = 0; o < outer; o++) {
        for (int32_t in = 0; in < inner; in++) {
            float32_t best_val = t->data[(o * dim_size) * inner + in];
            int32_t best_idx = 0;
            for (int32_t d = 1; d < dim_size; d++) {
                const float32_t v = t->data[(o * dim_size + d) * inner + in];
                if (v > best_val) { best_val = v; best_idx = d; }
            }
            out->data[o * inner + in] = static_cast<float>(best_idx);
        }
    }
    return out;
}

// ═══════════════════════════════════════════════════════════════════════════
// Schicht 3: Autograd
// ═══════════════════════════════════════════════════════════════════════════

void aiml_tensor_set_requires_grad(void* tv, int32_t flag) {
    auto* const t = static_cast<AimlTensor*>(tv);
    t->requires_grad = flag;
    if (flag != 0) { t->is_param = 1; }  // weights survive begin_graph
}

int32_t aiml_tensor_requires_grad(void* tv) {
    return (static_cast<AimlTensor*>(tv))->requires_grad;
}

void* aiml_tensor_grad(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    void* ret_val = nullptr;
    if (!(t->grad == nullptr)) {
        // Return a view tensor over the grad data
        auto* const g = static_cast<AimlTensor*>(aiml_xmalloc(sizeof(AimlTensor)));
        g->data = t->grad;
        g->ndim = t->ndim;
        g->shape = static_cast<int*>(aiml::rt::mem_alloc(t->ndim * sizeof(int)));
        aiml::rt::mem_copy(g->shape, t->shape, t->ndim * sizeof(int));
        g->size = t->size;
        g->requires_grad = 0;
        g->grad = nullptr;
        g->grad_node_id = -1;
        g->owns_data = 0;  // does NOT own the grad data
        g->is_param = 0;
        g_all_tensors.insert(g);
        ret_val = g;
    }
    return ret_val;
}

void aiml_tensor_zero_grad(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    if (t->grad != nullptr) { aiml::rt::mem_fill(t->grad, 0, t->size * sizeof(float)); }
}

void aiml_tensor_begin_graph(void) {
    // 1. Free ephemeral tensors from PREVIOUS iteration.
    //    Arena tensors: just remove tracking (data freed in bulk by arena_reset).
    //    Malloc tensors: free individually.
    const int32_t freed_count = static_cast<int>(g_pending_free.size());
    size_t freed_bytes = 0;
    for (auto* t : g_pending_free) {
        freed_bytes += t->size * sizeof(float);
        if (t->grad != nullptr) { freed_bytes += t->size * sizeof(float); }
        aiml_tensor_free(t);  // arena_owns check inside prevents double-free
    }
    g_pending_free.clear();

    // 2. Reset arena — instant bulk free of all ephemeral data
    arena_reset();

    g_graph_epoch++;

    // 3. Collect tensors for freeing at NEXT begin_graph.
    //    - is_param=0: always collect (graph outputs, slices, masks)
    //    - is_param=1 + requires_grad=0 + grad_node_id=-1 + stale epoch:
    //      user-allocated temporaries (e.g. ids_to_tensor outputs)
    int32_t collected = 0;
    int32_t stale = 0;
    for (auto* t : g_all_tensors) {
        if (t->is_param == 0) {
            g_pending_free.push_back(t);
            collected++;
        } else if (t->keep == 0 && t->requires_grad == 0 && t->grad_node_id == -1
                   && t->alloc_epoch < g_graph_epoch - 1) {
            // spec/50 §14.1: a tensor the caller marked with `tensor.keep` is theirs to free.
            // Without the flag this branch also swept up index and constant tensors built
            // BEFORE the loop (tensor.zeros for ids: is_param=1, no grad, no graph node), and
            // the second iteration read freed memory — embedding_lookup then crashed on a
            // nonsense shape.
            g_pending_free.push_back(t);
            collected++;
            stale++;
        } else {
            // No other case.
        }
    }

    // Diagnostic
    static thread_local int32_t bg_call = 0;
    bg_call++;
    if (false) {
        const size_t arena_kb = g_arena.active ? (g_arena.peak * sizeof(float)) / 1024 : 0;
        aiml::rt::err_print("[GC] #%d freed=%d(%.1fMB) collected=%d(stale=%d) live=%zu params=%zu arena_peak=%zuKB\n",
                bg_call, freed_count, static_cast<double>(freed_bytes) / (1024.0*1024.0), collected, stale,
                g_all_tensors.size(), g_all_tensors.size() - collected, arena_kb);
    }

    // 4. Reset grad_node_id for next iteration
    for (auto* t : g_all_tensors) {
        t->grad_node_id = -1;
    }

    // 5. Free graph metadata (int_data copies).
    for (auto& n : g_graph) {
        if (n.int_data != nullptr) { aiml::rt::mem_release(n.int_data); n.int_data = nullptr; }
    }
    g_graph.clear();
}

// Free ALL thread-local tensors and reset graph state.
// Must be called by worker threads before exit, after PS has consumed all grad pointers.
// Fixes the leak: is_param=1 clones survive begin_graph and are never freed otherwise.
void aiml_tensor_thread_cleanup(void) {
    // Free g_graph int_data
    for (auto& n : g_graph) {
        if (n.int_data != nullptr) { aiml::rt::mem_release(n.int_data); n.int_data = nullptr; }
    }
    g_graph.clear();
    g_pending_free.clear();

    // Free every tensor tracked on this thread (both is_param=0 and is_param=1)
    std::vector<AimlTensor*> all(g_all_tensors.begin(), g_all_tensors.end());
    g_all_tensors.clear();
    for (auto* t : all) {
        if (t->owns_data != 0 && t->data != nullptr && !arena_owns(t->data)) { aiml::rt::mem_release(t->data); }
        if (t->shape != nullptr)                                          { aiml::rt::mem_release(t->shape); }
        if (t->grad != nullptr  && !arena_owns(t->grad))                  { aiml::rt::mem_release(t->grad); }
        struct_free(t);
    }

    // Reset arena
    arena_reset();
    g_graph_epoch = 0;

    // Drain the thread-local struct pool: since pool entries are raw AimlTensor*
    // allocated with malloc, they must be freed explicitly — the vector destructor
    // only destroys the vector, not the pointed-to objects. (The holder's destructor
    // does the same at thread exit; this explicit drain covers thread-reuse resets.)
    for (auto* t : g_struct_pool_holder.pool) { aiml::rt::mem_release(t); }
    g_struct_pool_holder.pool.clear();

    // Free MHA scratch buffers. These are plain float* (no destructor) so they
    // would otherwise be leaked on thread-reuse (glibc re-initialises TLS to nullptr,
    // losing the pointer without freeing the malloc'd block).
    if (g_mha_Q != nullptr)      { aiml::rt::mem_release(g_mha_Q);      g_mha_Q      = nullptr; }
    if (g_mha_K != nullptr)      { aiml::rt::mem_release(g_mha_K);      g_mha_K      = nullptr; }
    if (g_mha_V != nullptr)      { aiml::rt::mem_release(g_mha_V);      g_mha_V      = nullptr; }
    if (g_mha_scores != nullptr) { aiml::rt::mem_release(g_mha_scores); g_mha_scores = nullptr; }
    if (g_mha_attn != nullptr)   { aiml::rt::mem_release(g_mha_attn);   g_mha_attn   = nullptr; }
    if (g_mha_cat != nullptr)    { aiml::rt::mem_release(g_mha_cat);    g_mha_cat    = nullptr; }
    g_mha_max_seq   = 0;
    g_mha_max_embed = 0;
}

// ── Backward implementations ────────────────────────────────────────────

// Helper: accumulate with broadcast reduce — when input is smaller than output,
// sum the output gradient along the broadcast dimensions.
namespace {
static void accum_grad_broadcast(AimlTensor* input, const float32_t* og, int32_t out_size) {
    ensure_grad(input);
    const int32_t in_size = input->size;
    if (in_size == out_size) {
        // Same shape — direct accumulation
        for (int32_t i = 0; i < in_size; i++) { input->grad[i] += og[i]; }
    } else {
        // Broadcast case: sum-reduce og into input->grad
        // Works for [seq,dim] + [dim] → sum over seq positions
        for (int32_t i = 0; i < out_size; i++) {
            input->grad[i % in_size] += og[i];
        }
    }
}

static void backward_add(GradNode& n) {
    float32_t* og = n.output->grad;
    int32_t sz = n.output->size;
    if (n.inputs[0]->requires_grad != 0) { accum_grad_broadcast(n.inputs[0], og, sz); }
    if (n.inputs[1]->requires_grad != 0) { accum_grad_broadcast(n.inputs[1], og, sz); }
}

static void backward_sub(GradNode& n) {
    float32_t* og = n.output->grad;
    int32_t sz = n.output->size;
    if (n.inputs[0]->requires_grad != 0) { accum_grad(n.inputs[0], og, std::min(sz, n.inputs[0]->size)); }
    if (n.inputs[1]->requires_grad != 0) {
        // b may be broadcast (b[i % b.size], as in the forward pass): sum-reduce.
        auto* const b = n.inputs[1];
        ensure_grad(b);
        for (int32_t i = 0; i < sz; i++) { b->grad[i % b->size] -= og[i]; }
    }
}

static void backward_mul(GradNode& n) {
    float32_t* og = n.output->grad;
    auto* a = n.inputs[0];
    auto* b = n.inputs[1];
    int32_t sz = n.output->size;
    if (a->requires_grad != 0) {
        ensure_grad(a);
        for (int32_t i = 0; i < std::min(sz, a->size); i++) {
            a->grad[i] += og[i] * b->data[i % b->size];
        }
    }
    if (b->requires_grad != 0) {
        // b may be broadcast (b[i % b.size], as in the forward pass): sum-reduce.
        ensure_grad(b);
        for (int32_t i = 0; i < sz; i++) {
            b->grad[i % b->size] += og[i] * a->data[i % a->size];
        }
    }
}

static void backward_mul_scalar(GradNode& n) {
    if (n.inputs[0]->requires_grad != 0) {
        ensure_grad(n.inputs[0]);
        float32_t s = n.scalar_arg;
        float32_t* og = n.output->grad;
        for (int32_t i = 0; i < n.inputs[0]->size; i++) {
            n.inputs[0]->grad[i] += og[i] * s;
        }
    }
}

static void backward_neg(GradNode& n) {
    if (n.inputs[0]->requires_grad != 0) {
        ensure_grad(n.inputs[0]);
        float32_t* og = n.output->grad;
        for (int32_t i = 0; i < n.inputs[0]->size; i++) {
            n.inputs[0]->grad[i] -= og[i];
        }
    }
}

// Reshape: data layout in memory is identical (same flat float* on input
// and output), only shape header differs.  Gradient propagates element-wise.
static void backward_reshape(GradNode& n) {
    if (n.inputs[0]->requires_grad != 0) {
        ensure_grad(n.inputs[0]);
        float32_t* og = n.output->grad;
        if (og == nullptr) { return; }
        for (int32_t i = 0; i < n.inputs[0]->size; i++) {
            n.inputs[0]->grad[i] += og[i];
        }
    }
}

// Transpose: route each output grad element back to the source position it
// was read from (int_arg = d0, scalar_arg = d1).
static void backward_transpose(GradNode& n) {
    auto* const src = n.inputs[0];
    const float32_t* const og = n.output->grad;
    if (src->requires_grad != 0 && og != nullptr) {
        ensure_grad(src);
        float32_t* const sg = src->grad;
        transpose_for_each(src->shape, src->ndim, n.int_arg, static_cast<int32_t>(n.scalar_arg),
                           [sg, og](int32_t s, int32_t o) { sg[s] += og[o]; });
    }
}

static void backward_concat(GradNode& n) {
    // Backward of concat: split every output row (along dim) back into its
    // a-part and b-part.  outer/inner as in the forward pass; covers 1-D, 2-D
    // and N-D with any dim (the N-D dim > 0 case used to take a flat split).
    const float32_t* const og = n.output->grad;
    const int32_t dim = n.int_arg;
    auto* const a = n.inputs[0];
    auto* const b = n.inputs[1];
    int32_t outer = 1;
    int32_t inner = 1;
    for (int32_t i = 0; i < dim; i++) { outer *= a->shape[i]; }
    for (int32_t i = dim + 1; i < a->ndim; i++) { inner *= a->shape[i]; }
    const int32_t a_blk = a->shape[dim] * inner;
    const int32_t b_blk = b->shape[dim] * inner;
    const int32_t o_blk = a_blk + b_blk;
    if (a->requires_grad != 0) { ensure_grad(a); }
    if (b->requires_grad != 0) { ensure_grad(b); }
    for (int32_t o = 0; o < outer; o++) {
        if (a->requires_grad != 0) {
            for (int32_t k = 0; k < a_blk; k++) { a->grad[o * a_blk + k] += og[o * o_blk + k]; }
        }
        if (b->requires_grad != 0) {
            for (int32_t k = 0; k < b_blk; k++) { b->grad[o * b_blk + k] += og[o * o_blk + a_blk + k]; }
        }
    }
}

static void backward_matmul(GradNode& n) {
    auto* a = n.inputs[0];
    auto* b = n.inputs[1];
    float32_t* og = n.output->grad;

    if (a->ndim == 2 && b->ndim == 2) {
        int32_t M = a->shape[0];
        int32_t K = a->shape[1];
        int32_t N = b->shape[1];
        // ∂a = og @ b^T  (M x N) @ (N x K) = (M x K)
        if (a->requires_grad != 0) {
            ensure_grad(a);
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                        M, K, N, 1.0F, og, N, b->data, N, 1.0F, a->grad, K);
        }
        // ∂b = a^T @ og  (K x M) @ (M x N) = (K x N)
        if (b->requires_grad != 0) {
            ensure_grad(b);
            cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                        K, N, M, 1.0F, a->data, K, og, N, 1.0F, b->grad, N);
        }
    } else if (a->ndim == 1 && b->ndim == 1) {
        // Dot product backward: ∂a = og * b, ∂b = og * a
        float32_t g = og[0];
        if (a->requires_grad != 0) {
            ensure_grad(a);
            for (int32_t i = 0; i < a->size; i++) { a->grad[i] += g * b->data[i]; }
        }
        if (b->requires_grad != 0) {
            ensure_grad(b);
            for (int32_t i = 0; i < b->size; i++) { b->grad[i] += g * a->data[i]; }
        }
    } else if (a->ndim == 3 && b->ndim == 3) {
        int32_t batch = a->shape[0];
        int32_t M = a->shape[1];
        int32_t K = a->shape[2];
        int32_t N = b->shape[2];
        for (int32_t bi = 0; bi < batch; bi++) {
            if (a->requires_grad != 0) {
                ensure_grad(a);
                cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                            M, K, N, 1.0F,
                            &og[bi * M * N], N,
                            &b->data[bi * K * N], N,
                            1.0F, &a->grad[bi * M * K], K);
            }
            if (b->requires_grad != 0) {
                ensure_grad(b);
                cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                            K, N, M, 1.0F,
                            &a->data[bi * M * K], K,
                            &og[bi * M * N], N,
                            1.0F, &b->grad[bi * K * N], N);
            }
        }
    } else if (a->ndim == 3 && b->ndim == 2) {
        // [B, M, K] @ [K, N] → [B, M, N]
        // ∂a[bi] = og[bi] @ b^T   [M,N] @ [N,K] = [M,K]
        // ∂b    = sum_bi a[bi]^T @ og[bi]   [K,M] @ [M,N] = [K,N]
        int32_t B = a->shape[0];
        int32_t M = a->shape[1];
        int32_t K = a->shape[2];
        int32_t N = b->shape[1];
        for (int32_t bi = 0; bi < B; bi++) {
            if (a->requires_grad != 0) {
                ensure_grad(a);
                cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                            M, K, N, 1.0F,
                            &og[bi * M * N], N,
                            b->data, N,
                            1.0F, &a->grad[bi * M * K], K);
            }
            if (b->requires_grad != 0) {
                ensure_grad(b);
                cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                            K, N, M, 1.0F,
                            &a->data[bi * M * K], K,
                            &og[bi * M * N], N,
                            1.0F, b->grad, N);
            }
        }
    } else {
        // No other case.
    }
}

static void backward_relu(GradNode& n) {
    if (n.inputs[0]->requires_grad != 0) {
        ensure_grad(n.inputs[0]);
        float32_t* og = n.output->grad;
        float32_t* inp = n.inputs[0]->data;
        for (int32_t i = 0; i < n.inputs[0]->size; i++) {
            n.inputs[0]->grad[i] += og[i] * (inp[i] > 0.0F ? 1.0F : 0.0F);
        }
    }
}

static void backward_gelu(GradNode& n) {
    if (n.inputs[0]->requires_grad != 0) {
        ensure_grad(n.inputs[0]);
        float32_t* og = n.output->grad;
        float32_t* x = n.inputs[0]->data;
        const float32_t c = 0.7978845608F;
        for (int32_t i = 0; i < n.inputs[0]->size; i++) {
            float32_t xi = x[i];
            float32_t inner = c * (xi + 0.044715F * xi * xi * xi);
            float32_t tanh_val = tanhf(inner);
            float32_t sech2 = 1.0F - tanh_val * tanh_val;
            float32_t inner_deriv = c * (1.0F + 3.0F * 0.044715F * xi * xi);
            float32_t gelu_grad = 0.5F * (1.0F + tanh_val) + 0.5F * xi * sech2 * inner_deriv;
            n.inputs[0]->grad[i] += og[i] * gelu_grad;
        }
    }
}

static void backward_tanh(GradNode& n) {
    if (n.inputs[0]->requires_grad != 0) {
        ensure_grad(n.inputs[0]);
        float32_t* og = n.output->grad;
        float32_t* out_data = n.output->data;
        for (int32_t i = 0; i < n.inputs[0]->size; i++) {
            n.inputs[0]->grad[i] += og[i] * (1.0F - out_data[i] * out_data[i]);
        }
    }
}

static void backward_exp(GradNode& n) {
    if (n.inputs[0]->requires_grad != 0) {
        ensure_grad(n.inputs[0]);
        float32_t* og = n.output->grad;
        float32_t* out_data = n.output->data;
        for (int32_t i = 0; i < n.inputs[0]->size; i++) {
            n.inputs[0]->grad[i] += og[i] * out_data[i];
        }
    }
}

static void backward_log(GradNode& n) {
    if (n.inputs[0]->requires_grad != 0) {
        ensure_grad(n.inputs[0]);
        float32_t* og = n.output->grad;
        float32_t* inp = n.inputs[0]->data;
        for (int32_t i = 0; i < n.inputs[0]->size; i++) {
            n.inputs[0]->grad[i] += og[i] / (inp[i] + 1e-10F);
        }
    }
}

static void backward_softmax(GradNode& n) {
    auto* inp = n.inputs[0];
    if (!(inp->requires_grad == 0)) {
        ensure_grad(inp);
        float32_t* og = n.output->grad;
        float32_t* sm = n.output->data;
        int32_t dim = n.int_arg;

        if (dim == -1 || inp->ndim == 1) {
            // ∂a_i = s_i * (og_i - sum(og * s))
            float32_t dot = 0;
            for (int32_t i = 0; i < inp->size; i++) { dot += og[i] * sm[i]; }
            for (int32_t i = 0; i < inp->size; i++) {
                inp->grad[i] += sm[i] * (og[i] - dot);
            }
        } else if (inp->ndim == 2 && dim == 1) {
            int32_t rows = inp->shape[0];
            int32_t cols = inp->shape[1];
            for (int32_t r = 0; r < rows; r++) {
                float32_t dot = 0;
                for (int32_t c = 0; c < cols; c++) {
                    dot += og[r * cols + c] * sm[r * cols + c];
                }
                for (int32_t c = 0; c < cols; c++) {
                    inp->grad[r * cols + c] += sm[r * cols + c] * (og[r * cols + c] - dot);
                }
            }
        } else {
            // Fallback: flat
            float32_t dot = 0;
            for (int32_t i = 0; i < inp->size; i++) { dot += og[i] * sm[i]; }
            for (int32_t i = 0; i < inp->size; i++) {
                inp->grad[i] += sm[i] * (og[i] - dot);
            }
        }
    }
}

static void backward_sum(GradNode& n) {
    auto* inp = n.inputs[0];
    if (!(inp->requires_grad == 0)) {
        ensure_grad(inp);
        float32_t* og = n.output->grad;
        int32_t dim = n.int_arg;

        if (dim == -1) {
            // Broadcast scalar grad to all elements
            float32_t g = og[0];
            for (int32_t i = 0; i < inp->size; i++) { inp->grad[i] += g; }
        } else {
            int32_t outer = 1;
            int32_t inner = 1;
            for (int32_t i = 0; i < dim; i++) { outer *= inp->shape[i]; }
            for (int32_t i = dim + 1; i < inp->ndim; i++) { inner *= inp->shape[i]; }
            int32_t dim_size = inp->shape[dim];
            for (int32_t o = 0; o < outer; o++) {
                for (int32_t d = 0; d < dim_size; d++) {
                    for (int32_t in = 0; in < inner; in++) {
                        inp->grad[(o * dim_size + d) * inner + in] += og[o * inner + in];
                    }
                }
            }
        }
    }
}

static void backward_mean(GradNode& n) {
    auto* inp = n.inputs[0];
    if (!(inp->requires_grad == 0)) {
        ensure_grad(inp);
        float32_t* og = n.output->grad;
        int32_t dim = n.int_arg;

        if (dim == -1) {
            float32_t g = og[0] / static_cast<float>(inp->size);
            for (int32_t i = 0; i < inp->size; i++) { inp->grad[i] += g; }
        } else {
            float32_t div = static_cast<float>(inp->shape[dim]);
            int32_t outer = 1;
            int32_t inner = 1;
            for (int32_t i = 0; i < dim; i++) { outer *= inp->shape[i]; }
            for (int32_t i = dim + 1; i < inp->ndim; i++) { inner *= inp->shape[i]; }
            int32_t dim_size = inp->shape[dim];
            for (int32_t o = 0; o < outer; o++) {
                for (int32_t d = 0; d < dim_size; d++) {
                    for (int32_t in = 0; in < inner; in++) {
                        inp->grad[(o * dim_size + d) * inner + in] += og[o * inner + in] / div;
                    }
                }
            }
        }
    }
}

static void backward_layer_norm(GradNode& n) {
    auto* inp = n.inputs[0];
    auto* gamma = n.inputs[1];
    // auto* beta = n.inputs[2];  // beta grad is just og
    float32_t eps = n.scalar_arg;
    float32_t* og = n.output->grad;

    int32_t last_dim = inp->shape[inp->ndim - 1];
    int32_t batch = inp->size / last_dim;

    if (gamma->requires_grad != 0) { ensure_grad(gamma); }
    if (n.inputs[2]->requires_grad != 0) { ensure_grad(n.inputs[2]); }
    if (inp->requires_grad != 0) { ensure_grad(inp); }

    for (int32_t b = 0; b < batch; b++) {
        float32_t* row = &inp->data[b * last_dim];
        float32_t* grow = &og[b * last_dim];

        float32_t mean = 0;
        for (int32_t i = 0; i < last_dim; i++) { mean += row[i]; }
        mean /= static_cast<float>(last_dim);
        float32_t var = 0;
        for (int32_t i = 0; i < last_dim; i++) { float32_t d = row[i] - mean; var += d * d; }
        var /= static_cast<float>(last_dim);
        float32_t inv_std = 1.0F / sqrtf(fmaxf(var + eps, 0.0F));

        // Compute x_hat for this row
        std::vector<float> xhat(last_dim);
        for (int32_t i = 0; i < last_dim; i++) { xhat[i] = (row[i] - mean) * inv_std; }

        // gamma.grad += og * x_hat, beta.grad += og
        if (gamma->requires_grad != 0) {
            for (int32_t i = 0; i < last_dim; i++) { gamma->grad[i] += grow[i] * xhat[i]; }
        }
        if (n.inputs[2]->requires_grad != 0) {
            for (int32_t i = 0; i < last_dim; i++) { n.inputs[2]->grad[i] += grow[i]; }
        }

        if (inp->requires_grad != 0) {
            // dx = gamma * inv_std * (dout - mean(dout) - xhat * mean(dout * xhat))
            float32_t sum_dout = 0;
            float32_t sum_dout_xhat = 0;
            for (int32_t i = 0; i < last_dim; i++) {
                float32_t d = grow[i] * gamma->data[i];
                sum_dout += d;
                sum_dout_xhat += d * xhat[i];
            }
            float32_t N_inv = 1.0F / static_cast<float>(last_dim);
            for (int32_t i = 0; i < last_dim; i++) {
                float32_t d = grow[i] * gamma->data[i];
                inp->grad[b * last_dim + i] += inv_std * (d - N_inv * sum_dout - N_inv * xhat[i] * sum_dout_xhat);
            }
        }
    }
}

static void backward_embedding_lookup(GradNode& n) {
    auto* w = n.inputs[0];
    if (!(w->requires_grad == 0)) {
        ensure_grad(w);
        float32_t* og = n.output->grad;
        int32_t seq_len = n.int_arg;
        int32_t dim = w->shape[1];
        int32_t* ids = n.int_data;
        // scatter_add: for each token, add output grad row to weight grad row
        for (int32_t s = 0; s < seq_len; s++) {
            int32_t idx = ids[s];
            if (idx >= 0 && idx < w->shape[0]) {
                for (int32_t d = 0; d < dim; d++) {
                    w->grad[idx * dim + d] += og[s * dim + d];
                }
            }
        }
    }
}

static void backward_cross_entropy(GradNode& n) {
    auto* logits = n.inputs[0];
    if (!(logits->requires_grad == 0)) {
        ensure_grad(logits);
        int32_t batch = n.int_arg;
        int32_t classes = logits->shape[1];
        int32_t* targets = n.int_data;
        float32_t* og = n.output->grad;

        // Count valid (non-masked) positions for correct gradient scaling
        int32_t valid_count = 0;
        for (int32_t b = 0; b < batch; b++) {
            if (targets[b] >= 0 && targets[b] < classes) { valid_count++; }
        }
        if (valid_count != 0) {
            float32_t scale = og[0] / static_cast<float>(valid_count);

            // ∂logits = (softmax(logits) - one_hot(target)) / valid_count
            // Masked positions (target < 0) are skipped — no gradient contribution
            for (int32_t b = 0; b < batch; b++) {
                int32_t t = targets[b];
                if (t < 0 || t >= classes) { continue; }
                float32_t* row = &logits->data[b * classes];
                float32_t* grow = &logits->grad[b * classes];
                // Compute softmax
                float32_t mx = row[0];
                for (int32_t c = 1; c < classes; c++) { if (row[c] > mx) { mx = row[c]; } }
                float32_t sum = 0;
                for (int32_t c = 0; c < classes; c++) { sum += expf(row[c] - mx); }
                for (int32_t c = 0; c < classes; c++) {
                    float32_t sm = expf(row[c] - mx) / sum;
                    float32_t target_val = (c == t) ? 1.0F : 0.0F;
                    grow[c] += (sm - target_val) * scale;
                }
            }
        }
    }
}

static void backward_fused_mha(GradNode& node);  // forward decl

static void backward_slice(GradNode& n) {
    auto* src = n.inputs[0];
    if (!(src->requires_grad == 0)) {
        ensure_grad(src);
        int32_t dim   = n.int_arg;
        int32_t start = static_cast<int>(n.scalar_arg);
        auto* out = n.output;
        float32_t* og = out->grad;
        int32_t outer = 1;
        int32_t inner = 1;
        for (int32_t i = 0; i < dim; i++) { outer *= src->shape[i]; }
        for (int32_t i = dim + 1; i < src->ndim; i++) { inner *= src->shape[i]; }
        int32_t slice_len = out->shape[dim];
        for (int32_t o = 0; o < outer; o++) {
            for (int32_t s = 0; s < slice_len; s++) {
                float32_t* dst = &src->grad[(o * src->shape[dim] + start + s) * inner];
                float32_t* src_og = &og[(o * slice_len + s) * inner];
                for (int32_t k = 0; k < inner; k++) { dst[k] += src_og[k]; }
            }
        }
    }
}

static void backward_weighted_cross_entropy(GradNode& n) {
    auto* logits = n.inputs[0];
    if (!(logits->requires_grad == 0)) {
        ensure_grad(logits);
        auto* wt = static_cast<AimlTensor*>(n.inputs[1]);
        int32_t batch = n.int_arg;
        int32_t classes = logits->shape[1];
        int32_t* targets = n.int_data;
        float32_t* og = n.output->grad;
        float32_t* w = wt->data;

        float32_t Z = 0;
        for (int32_t b = 0; b < batch; b++) {
            if (targets[b] >= 0 && targets[b] < classes) { Z += w[b]; }
        }
        if (!(Z <= 0)) {

            for (int32_t b = 0; b < batch; b++) {
                int32_t t = targets[b];
                if (t < 0 || t >= classes) { continue; }
                float32_t* row = &logits->data[b * classes];
                float32_t* grow = &logits->grad[b * classes];
                float32_t scale = og[0] * w[b] / Z;
                float32_t mx = row[0];
                for (int32_t c = 1; c < classes; c++) { if (row[c] > mx) { mx = row[c]; } }
                float32_t sum = 0;
                for (int32_t c = 0; c < classes; c++) { sum += expf(row[c] - mx); }
                for (int32_t c = 0; c < classes; c++) {
                    float32_t sm = expf(row[c] - mx) / sum;
                    float32_t target_val = (c == t) ? 1.0F : 0.0F;
                    grow[c] += (sm - target_val) * scale;
                }
            }
        }
    }
}

static void backward_abs(GradNode& n) {
    auto* inp = n.inputs[0];
    if (!(inp->requires_grad == 0)) {
        ensure_grad(inp);
        float32_t* og = n.output->grad;
        for (int32_t i = 0; i < inp->size; i++) {
            float32_t x = inp->data[i];
            float32_t s = (x > 0) ? 1.0F : (x < 0) ? -1.0F : 0.0F;
            inp->grad[i] += og[i] * s;
        }
    }
}
}  // namespace

void aiml_tensor_backward(void* lv) {
    if (lv == nullptr) { aiml::rt::err_print("[AIML] FATAL: tensor.backward: loss is NULL\n"); return; }
    auto* const loss = static_cast<AimlTensor*>(lv);
    // Initialize loss gradient to 1.0
    ensure_grad(loss);
    for (int32_t i = 0; i < loss->size; i++) { loss->grad[i] = 1.0F; }

    // Backward dispatch table — indexed by OpType, O(1) lookup
    using BackwardFn = void(*)(GradNode&);
    static const std::array<BackwardFn, static_cast<size_t>(OpType::OP_COUNT)> dispatch = {
        backward_add,              // OP_ADD
        backward_sub,              // OP_SUB
        backward_mul,              // OP_MUL
        backward_mul_scalar,       // OP_MUL_SCALAR
        backward_matmul,           // OP_MATMUL
        backward_relu,             // OP_RELU
        backward_gelu,             // OP_GELU
        backward_tanh,             // OP_TANH
        backward_softmax,          // OP_SOFTMAX
        backward_exp,              // OP_EXP
        backward_log,              // OP_LOG
        backward_layer_norm,       // OP_LAYER_NORM
        backward_embedding_lookup, // OP_EMBEDDING_LOOKUP
        backward_cross_entropy,    // OP_CROSS_ENTROPY
        backward_sum,              // OP_SUM
        backward_mean,             // OP_MEAN
        backward_neg,              // OP_NEG
        backward_concat,           // OP_CONCAT
        backward_fused_mha,                // OP_FUSED_MHA
        backward_slice,                    // OP_SLICE
        backward_weighted_cross_entropy,   // OP_WEIGHTED_CROSS_ENTROPY
        backward_abs,                      // OP_ABS
        backward_reshape,                  // OP_RESHAPE
        backward_transpose,                // OP_TRANSPOSE
    };

    // Traverse graph in reverse order
    for (int32_t i = static_cast<int>(g_graph.size()) - 1; i >= 0; i--) {
        auto& node = g_graph[i];
        if (node.output->grad == nullptr) { continue; }
        dispatch[static_cast<size_t>(node.op)](node);
    }
}

void aiml_tensor_no_grad_begin(void) { g_no_grad = true; }
void aiml_tensor_no_grad_end(void) { g_no_grad = false; }

// ═══════════════════════════════════════════════════════════════════════════
// Optimizer: Adam
// ═══════════════════════════════════════════════════════════════════════════

void aiml_tensor_adam_step(void* pv, void* mv, void* vv,
                           float32_t lr, float32_t beta1, float32_t beta2, float32_t eps, int32_t step) {
    auto* const p = static_cast<AimlTensor*>(pv);
    auto* const m = static_cast<AimlTensor*>(mv);
    auto* const v = static_cast<AimlTensor*>(vv);
    // Adam states must survive GC.  Refreshing the epoch alone only helps while a step
    // happens at least every other begin_graph: a trainer that accumulates gradients over
    // N bags and steps ONCE (spec/50 §14.1 + §15) made the state stale, begin_graph freed
    // it, and the next step read freed memory — a SIGSEGV inside adam_step, no diagnosis
    // (measured 2026-11-21, prophecy_pretrain with batch 64).  `keep` holds for any N.
    m->is_param = 1;  m->keep = 1;  m->alloc_epoch = g_graph_epoch;
    v->is_param = 1;  v->keep = 1;  v->alloc_epoch = g_graph_epoch;
    if (p->grad == nullptr) { return; }

    const float32_t bc1 = 1.0F - powf(beta1, static_cast<float>(step));
    const float32_t bc2 = 1.0F - powf(beta2, static_cast<float>(step));

    for (int32_t i = 0; i < p->size; i++) {
        const float32_t g = p->grad[i];
        m->data[i] = beta1 * m->data[i] + (1.0F - beta1) * g;
        v->data[i] = beta2 * v->data[i] + (1.0F - beta2) * g * g;
        const float32_t m_hat = m->data[i] / bc1;
        const float32_t v_hat = v->data[i] / bc2;
        p->data[i] -= lr * m_hat / (sqrtf(fmaxf(v_hat, 0.0F)) + eps);
    }
}

// PS variant: applies Adam using an EXPLICIT grad tensor instead of param->grad.
// Used by the Parameter Server thread which receives averaged gradient tensors
// from worker threads and applies them to the master parameters.
void aiml_tensor_adam_step_with_grad(void* pv, void* mv, void* vv, void* gv,
                                      float32_t lr, float32_t beta1, float32_t beta2,
                                      float32_t eps, int32_t step) {
    auto* const p = static_cast<AimlTensor*>(pv);
    auto* const m = static_cast<AimlTensor*>(mv);
    auto* const v = static_cast<AimlTensor*>(vv);
    auto* const g = static_cast<AimlTensor*>(gv);
    if (p == nullptr || m == nullptr || v == nullptr || g == nullptr) { return; }
    m->is_param = 1;  m->keep = 1;  m->alloc_epoch = g_graph_epoch;
    v->is_param = 1;  v->keep = 1;  v->alloc_epoch = g_graph_epoch;

    const float32_t bc1 = 1.0F - powf(beta1, static_cast<float>(step));
    const float32_t bc2 = 1.0F - powf(beta2, static_cast<float>(step));

    for (int32_t i = 0; i < p->size; i++) {
        const float32_t gi = g->data[i];
        m->data[i] = beta1 * m->data[i] + (1.0F - beta1) * gi;
        v->data[i] = beta2 * v->data[i] + (1.0F - beta2) * gi * gi;
        const float32_t m_hat = m->data[i] / bc1;
        const float32_t v_hat = v->data[i] / bc2;
        p->data[i] -= lr * m_hat / (sqrtf(fmaxf(v_hat, 0.0F)) + eps);
    }
}

// ═══════════════════════════════════════════════════════════════════════════
// Concat
// ═══════════════════════════════════════════════════════════════════════════

void* aiml_tensor_concat(void* av, void* bv, int32_t dim) {
    TENSOR_NULL_CHECK(av != nullptr, "tensor.concat", "a", nullptr);
    TENSOR_NULL_CHECK(bv != nullptr, "tensor.concat", "b", nullptr);
    auto* const a = static_cast<AimlTensor*>(av);
    auto* const b = static_cast<AimlTensor*>(bv);
    if (a->ndim != b->ndim) { return nullptr; }
    if (dim < 0) { dim += a->ndim; }
    if (dim < 0 || dim >= a->ndim) { return nullptr; }

    // Build output shape: same as a except dim is a->shape[dim] + b->shape[dim]
    std::array<int32_t, 8> out_shape{};
    for (int32_t i = 0; i < a->ndim; i++) {
        if (i == dim) { out_shape[i] = a->shape[i] + b->shape[i]; }
        else {
            if (a->shape[i] != b->shape[i]) { return nullptr; } // shape mismatch
            out_shape[i] = a->shape[i];
        }
    }
    auto* const out = alloc_tensor(out_shape.data(), a->ndim, false);

    // Copy data: iterate in row-major order
    // For 2D [rows, cols] concat on dim=1: row i has a_cols + b_cols elements
    if (a->ndim == 2) {
        const int32_t rows = a->shape[0];
        if (dim == 1) {
            const int32_t a_cols = a->shape[1];
            const int32_t b_cols = b->shape[1];
            for (int32_t r = 0; r < rows; r++) {
                aiml::rt::mem_copy(&out->data[r * (a_cols + b_cols)],
                       &a->data[r * a_cols], a_cols * sizeof(float));
                aiml::rt::mem_copy(&out->data[r * (a_cols + b_cols) + a_cols],
                       &b->data[r * b_cols], b_cols * sizeof(float));
            }
        } else { // dim == 0
            aiml::rt::mem_copy(out->data, a->data, a->size * sizeof(float));
            aiml::rt::mem_copy(&out->data[a->size], b->data, b->size * sizeof(float));
        }
    } else if (a->ndim == 1) {
        aiml::rt::mem_copy(out->data, a->data, a->size * sizeof(float));
        aiml::rt::mem_copy(&out->data[a->size], b->data, b->size * sizeof(float));
    } else {
        // Generic N-D: compute strides and copy blocks
        // For now, use simple flat copy for dim=0 case
        if (dim == 0) {
            aiml::rt::mem_copy(out->data, a->data, a->size * sizeof(float));
            aiml::rt::mem_copy(&out->data[a->size], b->data, b->size * sizeof(float));
        } else {
            // Fallback: element-by-element (slow but correct)
            // TODO: optimize for common 3D cases
            int32_t outer = 1;
            int32_t inner_a = 1;
            int32_t inner_b = 1;
            for (int32_t i = 0; i < dim; i++) { outer *= a->shape[i]; }
            for (int32_t i = dim + 1; i < a->ndim; i++) { inner_a *= a->shape[i]; inner_b *= b->shape[i]; }
            const int32_t a_dim = a->shape[dim];
            const int32_t b_dim = b->shape[dim];
            const int32_t inner = inner_a; // same for a and b
            int32_t o_idx = 0;
            for (int32_t o = 0; o < outer; o++) {
                for (int32_t d = 0; d < a_dim; d++) {
                    for (int32_t i = 0; i < inner; i++) {
                        out->data[o_idx] = a->data[(o * a_dim + d) * inner + i]; ++o_idx;
                    }
                }
                for (int32_t d = 0; d < b_dim; d++) {
                    for (int32_t i = 0; i < inner; i++) {
                        out->data[o_idx] = b->data[(o * b_dim + d) * inner + i]; ++o_idx;
                    }
                }
            }
        }
    }

    if (needs_grad(a, b)) {
        out->requires_grad = 1;
        record_node(OpType::OP_CONCAT, out, a, b, 0.0F, dim);
    }
    return out;
}

// ── Causal Mask ──────────────────────────────────────────────────────────
// Returns [seq_len, seq_len] tensor: 0 on lower triangle + diagonal, -1e9 above
// Cached causal mask — same seq_len always produces identical mask.
// Stored as is_param=1 so it survives begin_graph forever.
// MUST be thread_local: multiple worker threads call this concurrently;
// a non-thread_local map causes a data race → heap corruption → SIGABRT.
namespace {
static thread_local std::unordered_map<int, AimlTensor*> g_causal_mask_cache;
}  // namespace

void* aiml_tensor_causal_mask(int32_t seq_len) {
    auto it = g_causal_mask_cache.find(seq_len);
    void* ret_val{};
    if (it != g_causal_mask_cache.end()) {
        ret_val = it->second;
    } else {
        // First call for this seq_len: build and cache
        std::array<int32_t, 2> shape = {seq_len, seq_len};
        AimlTensor* const t = alloc_tensor(shape.data(), 2, false, /*is_param_hint=*/1);
        for (int32_t i = 0; i < seq_len; i++) {
            for (int32_t j = 0; j < seq_len; j++) {
                t->data[i * seq_len + j] = (j > i) ? -1e9F : 0.0F;
            }
        }
        g_causal_mask_cache[seq_len] = t;
        ret_val = t;
    }
    return ret_val;
}

// Bulk convert int list to float tensor — replaces element-by-element ids_to_tensor loop
void* aiml_tensor_from_int_list(const int32_t* ids, int32_t count) {
    std::array<int32_t, 1> shape = {count};
    auto* const t = alloc_tensor(shape.data(), 1, false);  // ephemeral by default
    for (int32_t i = 0; i < count; i++) { t->data[i] = static_cast<float>(ids[i]); }
    return t;
}

// Bulk convert flat int array to 2D [batch x seq] float tensor for batched embedding lookup
void* aiml_tensor_from_int_list_batch(const int32_t* ids, int32_t batch, int32_t seq) {
    std::array<int32_t, 2> shape = {batch, seq};
    auto* const t = alloc_tensor(shape.data(), 2, false);
    for (int32_t i = 0; i < batch * seq; i++) { t->data[i] = static_cast<float>(ids[i]); }
    return t;
}

// ═══════════════════════════════════════════════════════════════════════════
// Fused Multi-Head Attention (Forward + Backward)
// ═══════════════════════════════════════════════════════════════════════════
// Replaces ~50 separate tensor ops per attention block with a single C call.
// x [S, E] @ W_Q/K/V [E, E] → Q/K/V [S, E]
// Per head: slice to [S, D], scaled dot-product attention, concat back
// Output: concat @ W_O [E, E] → [S, E]

// Scratch buffers — thread_local, forward-declared at top of file.

namespace {
static void mha_ensure_scratch(int32_t seq, int32_t embed) {
    if (!(seq <= g_mha_max_seq && embed <= g_mha_max_embed)) {
        const int32_t S = seq > g_mha_max_seq ? seq : g_mha_max_seq;
        const int32_t E = embed > g_mha_max_embed ? embed : g_mha_max_embed;
        g_mha_Q = static_cast<float*>(aiml::rt::mem_resize(g_mha_Q, S * E * sizeof(float)));
        g_mha_K = static_cast<float*>(aiml::rt::mem_resize(g_mha_K, S * E * sizeof(float)));
        g_mha_V = static_cast<float*>(aiml::rt::mem_resize(g_mha_V, S * E * sizeof(float)));
        g_mha_scores = static_cast<float*>(aiml::rt::mem_resize(g_mha_scores, S * S * sizeof(float)));
        g_mha_attn = static_cast<float*>(aiml::rt::mem_resize(g_mha_attn, S * S * sizeof(float)));
        g_mha_cat = static_cast<float*>(aiml::rt::mem_resize(g_mha_cat, S * E * sizeof(float)));
        g_mha_max_seq = S;
        g_mha_max_embed = E;
    }
}

// Single-sequence MHA forward: x_row[S,E] → out_row[S,E] (writes to out->data + b*S*E)
static void mha_forward_single(const float32_t* x_row, float32_t* out_row,
                                const float32_t* wq_data, const float32_t* wk_data,
                                const float32_t* wv_data, const float32_t* wo_data,
                                int32_t S, int32_t E, int32_t n_heads) {
    const int32_t D = E / n_heads;
    const float32_t scale = 1.0F / sqrtf(fmaxf(static_cast<float>(D), 0.0F));
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                S, E, E, 1.0F, x_row, E, wq_data, E, 0.0F, g_mha_Q, E);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                S, E, E, 1.0F, x_row, E, wk_data, E, 0.0F, g_mha_K, E);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                S, E, E, 1.0F, x_row, E, wv_data, E, 0.0F, g_mha_V, E);
    float32_t* const qh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const kh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const vh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const oh = static_cast<float*>(alloca(S * D * sizeof(float)));
    for (int32_t h = 0; h < n_heads; h++) {
        const int32_t off = h * D;
        for (int32_t s = 0; s < S; s++) {
            aiml::rt::mem_copy(&qh[s * D], &g_mha_Q[s * E + off], D * sizeof(float));
            aiml::rt::mem_copy(&kh[s * D], &g_mha_K[s * E + off], D * sizeof(float));
            aiml::rt::mem_copy(&vh[s * D], &g_mha_V[s * E + off], D * sizeof(float));
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                    S, S, D, scale, qh, D, kh, D, 0.0F, g_mha_scores, S);
        for (int32_t i = 0; i < S; i++) {
            for (int32_t j = i + 1; j < S; j++) { g_mha_scores[i * S + j] = -1e9F; }
            float32_t max_val = g_mha_scores[i * S];
            for (int32_t j = 1; j < S; j++) {
                if (g_mha_scores[i * S + j] > max_val) { max_val = g_mha_scores[i * S + j]; }
            }
            float32_t sum = 0.0F;
            for (int32_t j = 0; j < S; j++) {
                g_mha_attn[i * S + j] = expf(g_mha_scores[i * S + j] - max_val);
                sum += g_mha_attn[i * S + j];
            }
            const float32_t inv_sum = 1.0F / (sum + 1e-10F);
            for (int32_t j = 0; j < S; j++) { g_mha_attn[i * S + j] *= inv_sum; }
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                    S, D, S, 1.0F, g_mha_attn, S, vh, D, 0.0F, oh, D);
        for (int32_t s = 0; s < S; s++) {
            aiml::rt::mem_copy(&g_mha_cat[s * E + off], &oh[s * D], D * sizeof(float));
        }
    }
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                S, E, E, 1.0F, g_mha_cat, E, wo_data, E, 0.0F, out_row, E);
}
}  // namespace

void* aiml_tensor_fused_mha(void* xv, void* wqv, void* wkv, void* wvv, void* wov,
                              int32_t n_heads, int32_t embed_dim) {
    auto* const x  = static_cast<AimlTensor*>(xv);
    auto* const wq = static_cast<AimlTensor*>(wqv);
    auto* const wk = static_cast<AimlTensor*>(wkv);
    auto* const wv = static_cast<AimlTensor*>(wvv);
    auto* const wo = static_cast<AimlTensor*>(wov);
    if (x == nullptr || wq == nullptr || wk == nullptr || wv == nullptr || wo == nullptr) { return nullptr; }

    const int32_t E = embed_dim;

    // Batched: x is [B, S, E]
    if (x->ndim == 3) {
        const int32_t B = x->shape[0];
        const int32_t S = x->shape[1];
        mha_ensure_scratch(S, E);
        std::array<int32_t, 3> out_shape = {B, S, E};
        auto* const out = alloc_tensor(out_shape.data(), 3, false);
        if (out == nullptr) { return nullptr; }
        for (int32_t bi = 0; bi < B; bi++) {
            mha_forward_single(&x->data[bi * S * E], &out->data[bi * S * E],
                               wq->data, wk->data, wv->data, wo->data, S, E, n_heads);
        }
        if (needs_grad(x) || needs_grad(wq) || needs_grad(wk) || needs_grad(wv) || needs_grad(wo)) {
            out->requires_grad = 1;
            GradNode node;
            node.op = OpType::OP_FUSED_MHA;
            node.inputs[0] = x; node.inputs[1] = wq; node.inputs[2] = wk;
            node.inputs[3] = wv; node.inputs[4] = wo;
            node.n_inputs = 5; node.output = out;
            node.scalar_arg = 0.0F; node.int_arg = n_heads; node.int_data = nullptr;
            out->grad_node_id = static_cast<int>(g_graph.size());
            out->is_param = 0;
            g_graph.push_back(node);
        }
        return out;
    }

    // Single sequence: x is [S, E]
    const int32_t S = x->shape[0];
    mha_ensure_scratch(S, E);
    std::array<int32_t, 2> out_shape = {S, E};
    auto* const out = alloc_tensor(out_shape.data(), 2, false);
    if (out == nullptr) { return nullptr; }
    mha_forward_single(x->data, out->data, wq->data, wk->data, wv->data, wo->data, S, E, n_heads);

    if (needs_grad(x) || needs_grad(wq) || needs_grad(wk) || needs_grad(wv) || needs_grad(wo)) {
        out->requires_grad = 1;
        GradNode node;
        node.op = OpType::OP_FUSED_MHA;
        node.inputs[0] = x; node.inputs[1] = wq; node.inputs[2] = wk;
        node.inputs[3] = wv; node.inputs[4] = wo;
        node.n_inputs = 5; node.output = out;
        node.scalar_arg = 0.0F; node.int_arg = n_heads; node.int_data = nullptr;
        out->grad_node_id = static_cast<int>(g_graph.size());
        out->is_param = 0;
        g_graph.push_back(node);
    }
    return out;
}

// ── Fused MHA Backward ──────────────────────────────────────────────────
// Recomputes forward intermediates (Q, K, V, attn weights) for gradient calc.
// Gradients: d_x, d_wq, d_wk, d_wv, d_wo

// Single-sequence MHA backward — accumulates into d_x/d_wq/d_wk/d_wv/d_wo
namespace {
static void mha_backward_single(
        const float32_t* x_row, const float32_t* dout_row,
        float32_t* d_x_row,  // may be nullptr if not needed
        const AimlTensor* wq, const AimlTensor* wk, const AimlTensor* wv, const AimlTensor* wo,
        int32_t S, int32_t E, int32_t n_heads,
        bool need_dx, bool need_dwq, bool need_dwk, bool need_dwv, bool need_dwo) {
    const int32_t D = E / n_heads;
    const float32_t scale = 1.0F / sqrtf(fmaxf(static_cast<float>(D), 0.0F));

    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                S, E, E, 1.0F, x_row, E, wq->data, E, 0.0F, g_mha_Q, E);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                S, E, E, 1.0F, x_row, E, wk->data, E, 0.0F, g_mha_K, E);
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                S, E, E, 1.0F, x_row, E, wv->data, E, 0.0F, g_mha_V, E);

    float32_t* const d_cat = static_cast<float*>(aiml_xcalloc(S * E, sizeof(float)));
    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                S, E, E, 1.0F, dout_row, E, wo->data, E, 0.0F, d_cat, E);

    float32_t* const d_Q = static_cast<float*>(aiml_xcalloc(S * E, sizeof(float)));
    float32_t* const d_K = static_cast<float*>(aiml_xcalloc(S * E, sizeof(float)));
    float32_t* const d_V = static_cast<float*>(aiml_xcalloc(S * E, sizeof(float)));

    float32_t* const qh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const kh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const vh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const d_oh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const d_attn = static_cast<float*>(alloca(S * S * sizeof(float)));
    float32_t* const d_scores = static_cast<float*>(alloca(S * S * sizeof(float)));
    float32_t* const d_qh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const d_kh = static_cast<float*>(alloca(S * D * sizeof(float)));
    float32_t* const d_vh = static_cast<float*>(alloca(S * D * sizeof(float)));

    for (int32_t h = 0; h < n_heads; h++) {
        const int32_t off = h * D;
        for (int32_t s = 0; s < S; s++) {
            aiml::rt::mem_copy(&qh[s * D], &g_mha_Q[s * E + off], D * sizeof(float));
            aiml::rt::mem_copy(&kh[s * D], &g_mha_K[s * E + off], D * sizeof(float));
            aiml::rt::mem_copy(&vh[s * D], &g_mha_V[s * E + off], D * sizeof(float));
            aiml::rt::mem_copy(&d_oh[s * D], &d_cat[s * E + off], D * sizeof(float));
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                    S, S, D, scale, qh, D, kh, D, 0.0F, g_mha_scores, S);
        for (int32_t i = 0; i < S; i++) {
            for (int32_t j = i + 1; j < S; j++) { g_mha_scores[i * S + j] = -1e9F; }
            float32_t max_val = g_mha_scores[i * S];
            for (int32_t j = 1; j < S; j++) { if (g_mha_scores[i * S + j] > max_val) { max_val = g_mha_scores[i * S + j]; } }
            float32_t sum = 0.0F;
            for (int32_t j = 0; j < S; j++) { g_mha_attn[i * S + j] = expf(g_mha_scores[i * S + j] - max_val); sum += g_mha_attn[i * S + j]; }
            const float32_t inv = 1.0F / (sum + 1e-10F);
            for (int32_t j = 0; j < S; j++) { g_mha_attn[i * S + j] *= inv; }
        }
        float32_t* const oh_tmp = static_cast<float*>(alloca(S * D * sizeof(float)));
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                    S, D, S, 1.0F, g_mha_attn, S, vh, D, 0.0F, oh_tmp, D);
        for (int32_t s = 0; s < S; s++) {
            aiml::rt::mem_copy(&g_mha_cat[s * E + off], &oh_tmp[s * D], D * sizeof(float));
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                    S, S, D, 1.0F, d_oh, D, vh, D, 0.0F, d_attn, S);
        cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                    S, D, S, 1.0F, g_mha_attn, S, d_oh, D, 0.0F, d_vh, D);
        for (int32_t i = 0; i < S; i++) {
            float32_t dot = 0.0F;
            for (int32_t j = 0; j < S; j++) { dot += d_attn[i * S + j] * g_mha_attn[i * S + j]; }
            for (int32_t j = 0; j < S; j++) {
                d_scores[i * S + j] = g_mha_attn[i * S + j] * (d_attn[i * S + j] - dot);
            }
        }
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
                    S, D, S, scale, d_scores, S, kh, D, 0.0F, d_qh, D);
        cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                    S, D, S, scale, d_scores, S, qh, D, 0.0F, d_kh, D);
        for (int32_t s = 0; s < S; s++) {
            for (int32_t d = 0; d < D; d++) {
                d_Q[s * E + off + d] += d_qh[s * D + d];
                d_K[s * E + off + d] += d_kh[s * D + d];
                d_V[s * E + off + d] += d_vh[s * D + d];
            }
        }
    }
    if (need_dwq) { cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                               E, E, S, 1.0F, x_row, E, d_Q, E, 1.0F, wq->grad, E); }
    if (need_dwk) { cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                               E, E, S, 1.0F, x_row, E, d_K, E, 1.0F, wk->grad, E); }
    if (need_dwv) { cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                               E, E, S, 1.0F, x_row, E, d_V, E, 1.0F, wv->grad, E); }
    if (need_dwo) { cblas_sgemm(CblasRowMajor, CblasTrans, CblasNoTrans,
                               E, E, S, 1.0F, g_mha_cat, E, dout_row, E, 1.0F, wo->grad, E); }
    if (need_dx && d_x_row != nullptr) {
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                    S, E, E, 1.0F, d_Q, E, wq->data, E, 1.0F, d_x_row, E);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                    S, E, E, 1.0F, d_K, E, wk->data, E, 1.0F, d_x_row, E);
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasTrans,
                    S, E, E, 1.0F, d_V, E, wv->data, E, 1.0F, d_x_row, E);
    }
    aiml::rt::mem_release(d_cat); aiml::rt::mem_release(d_Q); aiml::rt::mem_release(d_K); aiml::rt::mem_release(d_V);
}

static void backward_fused_mha(GradNode& node) {
    auto* x  = node.inputs[0];
    auto* wq = node.inputs[1];
    auto* wk = node.inputs[2];
    auto* wv = node.inputs[3];
    auto* wo = node.inputs[4];
    auto* out = node.output;
    int32_t n_heads = node.int_arg;

    int32_t E = (x->ndim == 3) ? x->shape[2] : x->shape[1];
    mha_ensure_scratch((x->ndim == 3) ? x->shape[1] : x->shape[0], E);

    bool need_dx  = x->requires_grad;
    bool need_dwq = wq->requires_grad;
    bool need_dwk = wk->requires_grad;
    bool need_dwv = wv->requires_grad;
    bool need_dwo = wo->requires_grad;
    if (need_dwq) { ensure_grad(wq); }
    if (need_dwk) { ensure_grad(wk); }
    if (need_dwv) { ensure_grad(wv); }
    if (need_dwo) { ensure_grad(wo); }
    if (need_dx)  { ensure_grad(x); }

    float32_t* dout = out->grad;

    // Batched: x [B, S, E]
    if (x->ndim == 3) {
        int32_t B = x->shape[0];
        int32_t S = x->shape[1];
        for (int32_t bi = 0; bi < B; bi++) {
            mha_backward_single(&x->data[bi * S * E], &dout[bi * S * E],
                                need_dx ? &x->grad[bi * S * E] : nullptr,
                                wq, wk, wv, wo, S, E, n_heads,
                                need_dx, need_dwq, need_dwk, need_dwv, need_dwo);
        }
    } else {

        // Single sequence: x [S, E]
        int32_t S = x->shape[0];
        mha_ensure_scratch(S, E);
        mha_backward_single(x->data, dout,
                            need_dx ? x->grad : nullptr,
                            wq, wk, wv, wo, S, E, n_heads,
                            need_dx, need_dwq, need_dwk, need_dwv, need_dwo);
    }
}
}  // namespace

// ═══════════════════════════════════════════════════════════════════════════
// Utility
// ═══════════════════════════════════════════════════════════════════════════

void aiml_tensor_print(void* tv, const char* label) {
    auto* const t = static_cast<AimlTensor*>(tv);
    aiml::rt::out_print("tensor(%s): shape=[", label != nullptr ? label : "");
    for (int32_t i = 0; i < t->ndim; i++) {
        if (i != 0) { aiml::rt::out_print(","); }
        aiml::rt::out_print("%d", t->shape[i]);
    }
    aiml::rt::out_print("], size=%d, requires_grad=%d\n  data=[", t->size, t->requires_grad);
    const int32_t show = t->size < 20 ? t->size : 20;
    for (int32_t i = 0; i < show; i++) {
        if (i != 0) { aiml::rt::out_print(", "); }
        aiml::rt::out_print("%.4f", t->data[i]);
    }
    if (t->size > 20) { aiml::rt::out_print(", ..."); }
    aiml::rt::out_print("]\n");
}

void aiml_tensor_fill(void* tv, float32_t val) {
    auto* const t = static_cast<AimlTensor*>(tv);
    if (t != nullptr) {
        for (int32_t i = 0; i < t->size; i++) { t->data[i] = val; }
    }
}

namespace {
static char* aiml_tensor_digest_to_hex(const unsigned char* bytes, uint32_t len) {
    char* const s = static_cast<char*>(aiml::rt::mem_alloc(static_cast<size_t>(len) * 2 + 1));
    char* ret_val = nullptr;
    if (s != nullptr) {
        static const char* const hex = "0123456789abcdef";
        for (uint32_t i = 0; i < len; ++i) {
            s[i * 2] = hex[bytes[i] >> 4];
            s[i * 2 + 1] = hex[bytes[i] & 0x0F];
        }
        s[static_cast<size_t>(len) * 2] = '\0';
        ret_val = s;
    }
    return ret_val;
}

static bool aiml_tensor_digest_i32(EVP_MD_CTX* ctx, int32_t v) {
    std::array<unsigned char, 4> b{};
    const uint32_t bits = static_cast<uint32_t>(v);
    b[0] = static_cast<unsigned char>((bits & 0xFFU));
    b[1] = static_cast<unsigned char>(((bits >> 8) & 0xFFU));
    b[2] = static_cast<unsigned char>(((bits >> 16) & 0xFFU));
    b[3] = static_cast<unsigned char>(((bits >> 24) & 0xFFU));
    return EVP_DigestUpdate(ctx, b.data(), sizeof(b)) == 1;
}
}  // namespace

// nullptr when OpenSSL fails at any step: a digest over part of the tensor
// would look valid and compare unequal for no visible reason.
char* aiml_tensor_sha256(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    EVP_MD_CTX* const ctx = EVP_MD_CTX_new();
    char* ret_val = nullptr;
    if (ctx != nullptr) {

        bool ok = EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1;

        const char magic[] = "AIML_TENSOR_SHA256_V1";
        if (ok) { ok = EVP_DigestUpdate(ctx, magic, sizeof(magic) - 1) == 1; }

        if (t == nullptr) {
            if (ok) { ok = aiml_tensor_digest_i32(ctx, -1); }
        } else {
            if (ok) { ok = aiml_tensor_digest_i32(ctx, static_cast<int32_t>(t->ndim)); }
            if (ok) { ok = aiml_tensor_digest_i32(ctx, static_cast<int32_t>(t->size)); }
            for (int32_t i = 0; i < t->ndim; ++i) {
                if (ok) { ok = aiml_tensor_digest_i32(ctx, static_cast<int32_t>(t->shape[i])); }
            }
            if (ok && t->data != nullptr && t->size > 0) {
                ok = EVP_DigestUpdate(ctx, t->data, static_cast<size_t>(t->size) * sizeof(float)) == 1;
            }
        }

        std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
        uint32_t dlen = 0;
        if (ok) { ok = EVP_DigestFinal_ex(ctx, digest.data(), &dlen) == 1; }
        EVP_MD_CTX_free(ctx);
        if (ok) {
            ret_val = aiml_tensor_digest_to_hex(digest.data(), dlen);
        }
    }
    return ret_val;
}

extern "C" void aiml_tensor_add_inplace(void* dstv, void* srcv) {
    auto* const dst = static_cast<AimlTensor*>(dstv);
    auto* const src = static_cast<AimlTensor*>(srcv);
    const int32_t n = dst->size < src->size ? dst->size : src->size;
    for (int32_t i = 0; i < n; i++) { dst->data[i] += src->data[i]; }
}

extern "C" void aiml_tensor_scale_inplace(void* tv, float32_t s) {
    auto* const t = static_cast<AimlTensor*>(tv);
    for (int32_t i = 0; i < t->size; i++) { t->data[i] *= s; }
}

extern "C" float32_t aiml_tensor_l2_norm_sq(void* tv) {
    auto* const t = static_cast<AimlTensor*>(tv);
    if (t == nullptr) { return 0.0F; }
    float32_t sum = 0.0F;
    for (int32_t i = 0; i < t->size; i++) { sum += t->data[i] * t->data[i]; }
    return sum;
}

// Returns scale factor for global gradient norm clipping.
// clip_norm <= 0 or norm_sq == 0: returns 1.0 (no clipping).
// Otherwise: returns min(1.0, clip_norm / sqrt(norm_sq)).
extern "C" float32_t aiml_compute_clip_scale(float32_t norm_sq, float32_t clip_norm) {
    if (clip_norm <= 0.0F || norm_sq <= 0.0F) { return 1.0F; }
    const float32_t norm = sqrtf(norm_sq);
    return norm > clip_norm ? clip_norm / norm : 1.0F;
}

// ═══════════════════════════════════════════════════════════════════════════
// Persistence — save/load tensor to/from AionDB Kv blob (auto-cached store)
// Blob format: [ndim:i32][shape[0]:i32]...[shape[ndim-1]:i32][float data]
// ═══════════════════════════════════════════════════════════════════════════


// Internal: get-or-create a persistent KV store by name (singleton-cached in db_runtime)
namespace {
static void* tensor_get_kv(const char* store_name) {
    return aiml_db_kv_open_persist(store_name, 0, nullptr);
}
}  // namespace

void aiml_tensor_save(void* tv, const char* store_name, const char* key) {
    if (tv == nullptr || store_name == nullptr || key == nullptr) { return; }
    auto* const t = static_cast<AimlTensor*>(tv);
    // If tensor is bound to DB (owns_data=0 and data points into a blob),
    // the data is already in the DB — no copy needed.
    if (t->owns_data == 0 && !arena_owns(t->data)) {
        // Bound tensor — data is already in DB. Just flush WAL if persistent.
        return;
    }
    void* const kv = tensor_get_kv(store_name);
    if (kv == nullptr) { return; }
    const int32_t header_bytes = (1 + t->ndim) * static_cast<int>(sizeof(int32_t));
    const int32_t data_bytes = t->size * static_cast<int>(sizeof(float));
    const int32_t total = header_bytes + data_bytes;
    char* const blob = static_cast<char*>(aiml::rt::mem_alloc(total));
    if (blob == nullptr) { return; }
    aiml::rt::mem_copy(blob, &t->ndim, sizeof(int32_t));
    aiml::rt::mem_copy(&blob[sizeof(int32_t)], t->shape, t->ndim * sizeof(int32_t));
    aiml::rt::mem_copy(&blob[header_bytes], t->data, data_bytes);
    aiml_db_kv_set_blob(kv, key, blob, total);
    aiml::rt::mem_release(blob);
}

void* aiml_tensor_load(const char* store_name, const char* key) {
    if (store_name == nullptr || key == nullptr) { return nullptr; }
    void* const kv = tensor_get_kv(store_name);
    if (kv == nullptr) { return nullptr; }
    int32_t blob_size = 0;
    void* const blob = aiml_db_kv_get_blob(kv, key, &blob_size);
    if (blob == nullptr || blob_size < static_cast<int>(sizeof(int32_t))) { return nullptr; }
    const char* p = static_cast<const char*>(blob);
    int32_t ndim{};
    aiml::rt::mem_copy(&ndim, p, sizeof(int32_t));
    p = &p[sizeof(int32_t)];
    if (ndim <= 0 || ndim > 8) { return nullptr; }
    const int32_t header_bytes = (1 + ndim) * static_cast<int>(sizeof(int32_t));
    if (blob_size < header_bytes) { return nullptr; }
    std::array<int32_t, 8> shape{};
    aiml::rt::mem_copy(shape.data(), p, ndim * sizeof(int32_t));
    p = &p[ndim * sizeof(int32_t)];
    auto* const t = alloc_tensor(shape.data(), ndim, false, /*is_param_hint=*/1);
    const int32_t data_bytes = t->size * static_cast<int>(sizeof(float));
    if (blob_size >= header_bytes + data_bytes) {
        aiml::rt::mem_copy(t->data, p, data_bytes);
    }
    return t;
}

// ── tensor.kv_evict: free in-memory map for a tensor store, keep WAL ──

void aiml_tensor_kv_evict(const char* store_name) {
    if (store_name != nullptr) {
        void* const kv = tensor_get_kv(store_name);
        if (kv != nullptr) { aiml_db_kv_evict(kv); }
    }
}

// ── tensor.bind: zero-copy binding to DB KV blob ──────────────────────
// If key exists: tensor.data points directly into DB blob (zero-copy load).
// If key doesn't exist: creates blob in DB, tensor.data points into it.
// In both cases: owns_data=0 (DB owns memory), adam_step modifies DB directly.
// tensor.save on a bound tensor is effectively a NOOP (data already in DB).
void* aiml_tensor_bind(const char* store_name, const char* key,
                        const int32_t* shape, int32_t ndim) {
    if (store_name == nullptr || key == nullptr || shape == nullptr || ndim <= 0) { return nullptr; }
    void* const kv = tensor_get_kv(store_name);
    if (kv == nullptr) { return nullptr; }

    const int32_t header_bytes = (1 + ndim) * static_cast<int>(sizeof(int32_t));
    const int32_t size = compute_size(shape, ndim);
    const int32_t data_bytes = size * static_cast<int>(sizeof(float));
    const int32_t total = header_bytes + data_bytes;

    // Check if key already exists with correct size
    int32_t blob_size = 0;
    void* existing = aiml_db_kv_get_blob(kv, key, &blob_size);

    if (existing == nullptr || blob_size < total) {
        // Create new blob: [ndim][shape...][zeroed float data]
        char* const blob = static_cast<char*>(aiml::rt::mem_alloc_zeroed(1, total));
        if (blob == nullptr) { return nullptr; }
        int32_t nd = ndim;
        aiml::rt::mem_copy(blob, &nd, sizeof(int32_t));
        aiml::rt::mem_copy(&blob[sizeof(int32_t)], shape, ndim * sizeof(int32_t));
        // float data is already zeroed by calloc
        aiml_db_kv_set_blob(kv, key, blob, total);
        aiml::rt::mem_release(blob);
        // Re-fetch to get stable pointer into DB storage
        existing = aiml_db_kv_get_blob(kv, key, &blob_size);
        if (existing == nullptr) { return nullptr; }
    }

    // Build tensor struct pointing directly into DB blob
    auto* const t = struct_alloc();
    if (t == nullptr) { return nullptr; }
    t->ndim = ndim;
    t->shape = static_cast<int*>(aiml::rt::mem_alloc(ndim * sizeof(int)));
    aiml::rt::mem_copy(t->shape, shape, ndim * sizeof(int));
    t->size = size;
    // Point data directly into DB blob (after header)
    t->data = reinterpret_cast<float*>((&static_cast<char*>(existing)[header_bytes]));
    t->owns_data = 0;  // DB owns this memory
    t->requires_grad = 0;
    t->grad = nullptr;
    t->grad_node_id = -1;
    t->is_param = 1;
    t->alloc_epoch = g_graph_epoch;
    g_all_tensors.insert(t);
    return t;
}
