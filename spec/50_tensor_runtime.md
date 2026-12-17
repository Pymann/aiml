# 50 — Tensor Runtime

The `tensor` namespace provides a complete tensor computation library with automatic differentiation (autograd), optimizer support, and persistence. All tensors are opaque heap pointers (`i8*`).

## 1. Type

```yaml
- decl: [t, tensor]   # tensor = i8* (opaque pointer to AimlTensor)
```

Tensors store `float32` data with up to 8 dimensions.

## 2. Lifecycle

| Function | Signature | Description |
|----------|-----------|-------------|
| `tensor.zeros` | `(d0, d1, ...) -> tensor` | Zero-filled tensor |
| `tensor.ones` | `(d0, d1, ...) -> tensor` | One-filled tensor |
| `tensor.randn` | `(d0, d1, ...) -> tensor` | Normal(0,1) random |
| `tensor.randn_ex` | `(mean, stddev, d0, d1, ...) -> tensor` | Normal(mean,stddev) random |
| `tensor.from_data` | `(data_ptr, d0, d1, ...) -> tensor` | From float array |
| `tensor.clone` | `(t) -> tensor` | Deep copy, detached: **not** on the autograd graph (§14.2). The copy of a parameter keeps `requires_grad`, the copy of a graph intermediate does not |
| `tensor.free` | `(t) -> void` | Free memory |
| `tensor.seed` | `(n) -> void` | Fix the start of the random generator (§17.1) |

**Important**: `randn_ex` takes mean/stddev as the **first two** arguments, followed by shape dimensions.

## 3. Scalar Access

| Form | Signature | Description |
|--------|-----------|-------------|
| `{ at: [t, i] }` | `-> f32` | Flat-index read; `i` outside `[0, t.len)` raises `IndexOutOfBoundsException` |
| `idx: [t, i, v]` | statement | Flat-index write (`v` converted to `f32`); same bounds as `at` |
| `t.item` | `() -> f32` | Scalar tensor to float |

Elements are read and written like every sequence (spec/71 §1.5); the methods `t.get(i)` and
`t.set(i, v)` are retired and name the forms above.

## 4. Shape / Metadata

| Method | Signature | Description |
|--------|-----------|-------------|
| `t.shape` | `(dim) -> i32` | Size along dimension |
| `t.ndim` | `() -> i32` | Number of dimensions |
| `t.len` | property `-> i32` | Total element count (spec/71 §2; `t.size()` is retired) |
| `t.empty` | property `-> i32` | `1` if the tensor has no element |
| `t.data_ptr` | `() -> i8*` | Raw float pointer |
| `t.sha256` | `() -> string` | SHA-256 over tensor shape and raw `float32` payload |

## 5. View Operations

| Function | Signature | Description |
|----------|-----------|-------------|
| `tensor.reshape` | `(t, d0, d1, ...) -> tensor` | Reshape (shared data) |
| `tensor.transpose` | `(t, d0, d1) -> tensor` | Swap two dimensions (copy) |
| `tensor.slice` | `(t, dim, start, end) -> tensor` | Slice along dimension (copy) |

All three are differentiable (§14.2).  `transpose` with `d0 == d1` or on a 1-D tensor returns an
unchanged copy that stays on the graph.

Arguments that do not fit are errors (§18.1): `reshape` to another number of elements, `transpose`
with a dimension the tensor does not have, `slice` along such a dimension or with a range that
selects nothing (`end` beyond the dimension is clamped, `start` is not). `slice` records `start` as
an integer, so the backward offset stays exact for sequences past 2^24.

**Negative dimension arguments are not uniform across ops** (known inconsistency): `softmax`,
`log_softmax` and `concat` count a negative `dim` from the back (`-1` = last); `sum`, `mean` and
`argmax` read `-1` as "over all dimensions"; `transpose` and `slice` do not accept a negative
`dim` at all. Pass non-negative dimensions unless you have checked the specific op.

## 6. Elementwise Operations

| Function | Signature | Description |
|----------|-----------|-------------|
| `tensor.add` | `(a, b) -> tensor` | Addition |
| `tensor.sub` | `(a, b) -> tensor` | Subtraction |
| `tensor.mul` | `(a, b) -> tensor` | Elementwise multiply |
| `tensor.div` | `(a, b) -> tensor` | Elementwise divide; division by zero gives `inf`/`nan` (IEEE 754) |
| `tensor.mul_scalar` | `(t, s) -> tensor` | Scalar multiply |
| `tensor.neg` | `(t) -> tensor` | Negate |

**Shape rule** — the same for `add`, `sub`, `mul` and `div`, and for either operand:

1. **Same number of elements**: element by element in storage order; the result has the shape of
   `a`.  (`[n, 1] + [n]` is therefore `[n, 1]`, not the `[n, n]` NumPy would build.)
2. **Otherwise NumPy broadcasting**: the shapes are aligned at the last dimension; a dimension of
   size 1, or one that is missing in front, stretches to the other operand's size.  The result has
   the broadcast shape.

   | `a` | `b` | result |
   |-----|-----|--------|
   | `[seq, dim]` | `[dim]` | `[seq, dim]` — a bias added to every row |
   | `[n, d]` | `[n, 1]` | `[n, d]` — one value per row |
   | `[dim]` | `[seq, dim]` | `[seq, dim]` — `a` is the stretched operand |
   | `[b, s, d]` | `[b, 1, d]` | `[b, s, d]` |
   | `[n, 1]` | `[d]` | `[n, d]` — both stretch |
   | `[n, d]` | `[1]` | `[n, d]` — a one-element tensor as a scalar |
3. **Anything else is an error** (§18.1), e.g. `[4, 3] + [2, 3]`.

All four are differentiable; the gradient of a stretched operand is the sum over the positions it
was stretched to (§14.2).

Until v2.0.0.18 the second operand was read as `b[i % b.size]` and the result always had the
shape of `a`.  That is right for `[seq, dim] + [dim]` and nothing else: `[2, 3] + [2, 1]` added
the two values alternately, `[dim] + [seq, dim]` dropped all rows but the first, and shapes that
fit in no way returned numbers without a diagnostic.

### In-Place Accumulation

Zero-allocation in-place operations for fused-multiply-add patterns. Modify the
`target` tensor directly — no new tensor is allocated, no arena memory is used.
Safe across `tensor.begin_graph` / `arena_reset` cycles because `target` must
already be heap-allocated (e.g. from `tensor.clone` of a parameter tensor).

| Function | Signature | Semantics |
|----------|-----------|-----------|
| `tensor.fma_inplace` | `(target, src, scale) -> void` | `target[i] += src[i] * scale` |
| `tensor.fma_sq_inplace` | `(target, src, scale) -> void` | `target[i] += src[i]² * scale` |
| `tensor.fma_abs_inplace` | `(target, src, scale) -> void` | `target[i] += |src[i]| * scale` |

**No autograd** — these are pure data mutations, not tracked by the compute graph.

Typical use: trajectory accumulation where S1/S2/R tensors live on the heap
and delta tensors are ephemeral (arena). The delta may be freed by a subsequent
`begin_graph`, but the target tensor survives because it was never arena-allocated.

```yaml
# Example: accumulate trajectory statistics in-place
- decl: [delta, tensor, { call: [tensor.sub, current_weight, initial_weight] }]
- call: [tensor.fma_inplace,     s1_accum, delta, alpha]   # S1 += alpha * delta
- call: [tensor.fma_sq_inplace,  s2_accum, delta, alpha]   # S2 += alpha * delta²
- call: [tensor.fma_abs_inplace, r_accum,  delta, alpha]   # R  += alpha * |delta|
```

## 7. Matmul

```yaml
- decl: [c, tensor, { call: [tensor.matmul, a, b] }]  # [M,K] x [K,N] -> [M,N]
```

Uses OpenBLAS `cblas_sgemm` for performance.

| `a` | `b` | result |
|-----|-----|--------|
| `[M, K]` | `[K, N]` | `[M, N]` |
| `[K]` | `[K]` | `[1]` — dot product |
| `[B, M, K]` | `[B, K, N]` | `[B, M, N]` — one product per batch entry |
| `[B, M, K]` | `[K, N]` | `[B, M, N]` — the same matrix for every batch entry |

Every other combination (2-D @ 1-D, 2-D @ 3-D, four dimensions) and every mismatch of the inner
or batch size is an error (§18.1).  Until v2.0.0.18 those returned a zero tensor in the shape of
`a`, and a 3-D product with differing inner sizes returned numbers read past the row.

## 8. Reduction

| Function | Signature | Description |
|----------|-----------|-------------|
| `tensor.sum` | `(t, dim) -> tensor` | Sum along dim (-1 = all) |
| `tensor.mean` | `(t, dim) -> tensor` | Mean along dim (-1 = all) |

`dim = -1` reduces **all elements** to a `[1]` tensor.  `dim = 0 … ndim-1` reduces along that
dimension, which disappears from the shape (`[2, 3, 4]` along 1 → `[2, 4]`).  Any other `dim` is
an error (§18.1) — here `-1` does *not* mean "last dimension", unlike `softmax` (§10).

The running sum is kept in double precision and rounded to f32 once at the end.  (With an f32
running sum, 10⁶ × 0.1 came out as 100958, and a sum of ones stopped counting at 16 777 216.)
The same holds for `tensor.l2_norm_sq` and the loss of the cross-entropy functions.

## 9. Unary Math

| Function | Description |
|----------|-------------|
| `tensor.exp` | Exponential |
| `tensor.log` | Natural logarithm, computed as `log(x + 1e-10)` (§18.2) |
| `tensor.tanh` | Hyperbolic tangent |
| `tensor.relu` | ReLU activation |
| `tensor.gelu` | GELU activation |

## 10. Composite Operations

| Function | Signature | Description |
|----------|-----------|-------------|
| `tensor.softmax` | `(t, dim = -1) -> tensor` | Softmax along `dim` |
| `tensor.log_softmax` | `(t, dim = -1) -> tensor` | Logarithm of the softmax along `dim`, computed as `x - logsumexp(x)` |
| `tensor.layer_norm` | `(t, gamma, beta, eps) -> tensor` | Layer normalization |
| `tensor.embedding_lookup` | `(weight, id_tensor, seq_len) -> tensor` | Embedding lookup |
| `tensor.cross_entropy` | `(logits, target_tensor, batch_size) -> tensor` | Cross-entropy loss |
| `tensor.weighted_cross_entropy` | `(logits, targets, weights, seq_len) -> tensor` | Weighted cross-entropy loss (autograd) |
| `tensor.abs` | `(t) -> tensor` | Element-wise absolute value (autograd) |
| `tensor.sign` | `(t) -> tensor` | Element-wise sign: -1/0/+1 (no autograd) |
| `tensor.step` | `(t) -> tensor` | Heaviside step: 0/0.5/1 (no autograd) |

**softmax / log_softmax — the dimension**: every fibre along `dim` is normalised on its own, for
any number of dimensions.  A negative `dim` counts from the end; `-1`, also the default when `dim`
is left out, is the **last** dimension.  A `dim` the tensor does not have is an error (§18.1).
Until v2.0.0.18 only 1-D tensors and `dim = 1` of a 2-D tensor were normalised per fibre; every
other call — three dimensions, `dim = 0`, `dim = -1`, no `dim` — normalised over the *whole*
tensor (`softmax(zeros [2, 2, 3], 2)` gave 1/12 instead of 1/3).

**Use `log_softmax` for a loss, not `log(softmax(x))`**: `tensor.log` computes `log(x + 1e-10)`
(so that `log(0)` stays finite), which flattens every probability below about 1e-9.  A target
class at `p = e⁻³⁰` gives a loss of 23.03 instead of 30 and a gradient of 0.0009 instead of 1 —
the worse the prediction, the weaker the correction.  `log_softmax` (and `cross_entropy`, which
computes the same internally) is exact:

```yaml
- decl: [logp, tensor, { call: [tensor.log_softmax, logits, 1] }]      # [batch, classes]
- decl: [loss, tensor, { call: [tensor.neg, { call: [tensor.sum, { call: [tensor.mul, logp, onehot] }, -1] }] }]
```

**Token ID convention**: `embedding_lookup`, `cross_entropy` and `weighted_cross_entropy` accept a 1D float tensor where each float is a float-encoded integer ID (e.g., `3.0` means token ID 3). The C runtime casts `float -> int` internally. This avoids needing a separate integer tensor type.

**weighted_cross_entropy**: Like `cross_entropy` but each position's loss is scaled by `weights[b]`. Normalization: `L = Σ_b w[b] * loss[b] / Σ_b w[b]` (only valid positions). Masked positions (target < 0) are skipped regardless of weight. Backward: `grad[b,c] = w[b] * (softmax[b,c] - one_hot[b,c]) / Z`.  The gradient flows to the logits only: `weights` are treated as constants, even if they carry `requires_grad`.

**Argument checks** (§18.1): `cross_entropy` / `weighted_cross_entropy` need 2-D logits and a `batch_size` of at most the number of logit rows, targets and weights; `embedding_lookup` needs 2-D weights and, for 1-D ids, `seq_len` of at most the number of ids; `layer_norm` needs `gamma` and `beta` with exactly as many values as the last dimension of the input; `fused_mha` needs an input whose last dimension is `embed_dim`, `n_heads` dividing `embed_dim`, and four `[embed_dim, embed_dim]` weight matrices.

## 11. Argmax

| Function | Signature | Description |
|----------|-----------|-------------|
| `tensor.argmax_scalar` | `(t) -> i32` | Index of maximum element |
| `tensor.argmax` | `(t, dim) -> tensor` | Argmax along dimension (-1 = over all elements → `[1]`); any other `dim` the tensor does not have is an error |

## 12. Concat

```yaml
- decl: [c, tensor, { call: [tensor.concat, a, b, dim] }]
```

Concatenates two tensors along `dim` (negative counts from the end). Used for multi-head attention head concatenation.  Both need the same number of dimensions and the same sizes outside `dim`; otherwise it is an error (§18.1).

## 13. Causal Mask

```yaml
- decl: [mask, tensor, { call: [tensor.causal_mask, seq_len] }]
```

Creates a `[seq_len, seq_len]` matrix: `0.0` on and below diagonal, `-1e9` above. Used in decoder self-attention to prevent attending to future tokens.

## 14. Autograd

The tensor runtime includes a full automatic differentiation engine.

### Control

| Function | Description |
|----------|-------------|
| `tensor.begin_graph` | Start recording operations for autograd |
| `tensor.backward` | `(loss) -> void` — Backpropagate gradients from loss |
| `tensor.no_grad_begin` | Disable gradient tracking (inference mode) |
| `tensor.no_grad_end` | Re-enable gradient tracking |

### Per-Tensor

| Method | Description |
|--------|-------------|
| `t.set_requires_grad` | `(flag) -> void` — Enable/disable gradient for parameter |
| `t.requires_grad` | `() -> i32` — Check if gradient enabled |
| `t.grad` | `() -> tensor` — Get gradient tensor |
| `t.zero_grad` | `() -> void` — Zero out accumulated gradients |

### Supported Backward Ops

Every operation in the list below records a graph node when one of its inputs has
`requires_grad=1`, and its output then carries `requires_grad=1` itself.  The exact list, and what
is deliberately left out, is §14.2.

### Gradient lifecycle (read before writing a training loop)

The runtime **accumulates** gradients into `t.grad` with `+=` on every backward
pass.  `tensor.begin_graph` resets the **graph** (arena + node list) but
**does not** zero parameter gradients.  Neither does `tensor.adam_step`.

That means **every training loop is responsible for calling `zero_grad`** on
each trainable parameter, otherwise gradients from previous iterations leak
into the next step.  Symptoms range from slow/incorrect convergence to
catastrophic loss explosion (often visible first as `inf`/`NaN` in larger
multi-head models with BCE-style auxiliary heads).  Two real incidents:

- `aiml/doc/issues/2026-06-04_autodiff_bce_multihead_gradient_accumulation.md`
- regression test: `aiml/tests/test_grad_lifecycle.aiml` (verifies the
  accumulator + zero_grad reset semantics)

**Required ordering** for every parameter `p`:

1. `tensor.begin_graph` once at the start of the iteration
2. forward pass (uses `p`)
3. `tensor.backward(loss)`
4. `tensor.adam_step(p, m, v, …)`
5. `p.zero_grad`   ← do not omit

Steps 4 and 5 are paired: every `adam_step` must be followed by a `zero_grad`
on the same tensor (or `zero_grad` must be called before the next
`backward`).  The runtime does not enforce this; missing it is silent.

If you intentionally want to accumulate gradients across multiple backward
passes (e.g. micro-batching), simply skip `zero_grad` until you have
accumulated all the desired contributions, then run `adam_step` + `zero_grad`
once.

**Multiple `backward` on one graph.** Calling `tensor.backward` more than once before the next
`begin_graph` — two separate losses over a shared body, or one loss twice — is well-defined: each
call recomputes the gradients of the graph's **intermediate** nodes from scratch and adds its
result into the leaf/parameter grads. So `backward(L1); backward(L2)` leaves each parameter with
`dL1/dp + dL2/dp`, and `backward(L); backward(L)` accumulates `2·dL/dp` (the ordinary accumulation
rule). This is what lets a multi-head model run one `backward` per head. Earlier the intermediate
grads from the first pass were left in place and re-propagated, double-counting the shared body
(tensor-runtime audit, 2026-12).

**`no_grad` nests.** `no_grad_begin`/`no_grad_end` keep a depth count, so an inner
`no_grad_begin`/`no_grad_end` pair does not re-enable gradients while an outer `no_grad` is still
open. Gradients resume only when the outermost pair closes.

### Training Pattern (multi-parameter)

```yaml
- call: [tensor.begin_graph]
- decl: [logits, tensor, { call: [model_forward, input, ...weights...] }]
- decl: [loss, tensor, { call: [tensor.cross_entropy, logits, targets, batch_size] }]
- call: [tensor.backward, loss]

# Adam step for every trainable parameter
- call: [tensor.adam_step, w1, m_w1, v_w1, lr, beta1, beta2, eps, step]
- call: [tensor.adam_step, b1, m_b1, v_b1, lr, beta1, beta2, eps, step]
- call: [tensor.adam_step, w2, m_w2, v_w2, lr, beta1, beta2, eps, step]

# MANDATORY: clear accumulated gradients before the next iteration
- call: [w1.zero_grad]
- call: [b1.zero_grad]
- call: [w2.zero_grad]
```

For larger models, factor the optimizer + zero_grad pair into a helper
function (see `tul/train/train_transformer.aiml` for a reference layout).

### 14.1 What `begin_graph` frees — and `tensor.keep`

`tensor.begin_graph` does more than reset the graph: it also **collects tensors for freeing** at
the next `begin_graph`.  The rule is ownership-based.

| Tensor | Collected? |
|--------|-----------|
| an **operation output** — a graph intermediate, slice, concat or mask (`is_param = 0`) | yes, at the next `begin_graph`, unless marked `tensor.keep` |
| anything the **caller allocated** — `zeros`, `ones`, `randn`, `from_data`, `load`, `clone`, `bind`, and every weight (`is_param = 1`) | no, never |

What the caller allocates belongs to the caller and is freed only by `tensor.free` or at thread
teardown; the runtime auto-collects only the intermediates its own operations produce.

This replaces an earlier age-based rule that also swept caller tensors "older than one epoch".
That rule could not tell an abandoned temporary from one the caller still held, and so it silently
freed frozen weights (`t.set_requires_grad(0)`), index tensors and loaded tensors mid-use — a
use-after-free, or, with the arena active, foreign values in place of the real ones (tensor-runtime
audit, 2026-12). An index or constant tensor built once before a loop no longer needs `tensor.keep`
to survive, though marking it is harmless.

Adam state (`m`, `v`) is caller-allocated (`tensor.zeros`, `is_param = 1`), so it now survives on
its own, through any number of `begin_graph` calls, whether or not a step happens in between.
`adam_step` still marks the `m`/`v` tensors it touches as `keep` defensively. Test:
`tests/test_tensor_adam_batched.aiml`.

`tensor.keep` is idempotent, takes no arguments, and is now needed only for a **held intermediate**:
an operation output you want to outlive the window it was built in (e.g. a cached causal mask, or a
value carried across `begin_graph`). A tensor marked `keep` is freed when its own binding goes away,
like any other value.

```yaml
- decl: [mask, tensor, { call: [tensor.causal_mask, 128] }]  # an op output
- call: [mask.keep]                                          # keep it across begin_graph
```

### 14.2 Which operations carry a gradient

**Differentiable** (a graph node and a backward pass):
`add`, `sub`, `mul`, `div`, `mul_scalar`, `neg`, `matmul`, `relu`, `gelu`, `tanh`, `exp`, `log`,
`softmax`, `log_softmax`, `layer_norm`, `embedding_lookup`, `cross_entropy`, `weighted_cross_entropy`, `abs`,
`sum`, `mean`, `concat`, `fused_mha`, and the view/shape operations `reshape`, `slice` and
`transpose`.

- `add`, `sub`, `mul`, `div` follow the shape rule of §6; the gradient of a stretched operand —
  `a` or `b` — is summed over the positions it was stretched to.  `div`: `∂/∂a = 1/b`,
  `∂/∂b = -a/b²`.
- `softmax` and `log_softmax` differentiate along the dimension they normalised (§10).
- `concat` splits the gradient back along any `dim`, for any number of dimensions.
- `transpose` routes each gradient element back to the position it was read from.  This is what a
  **tied output layer** needs: `logits = h @ tensor.transpose(emb, 0, 1)` gives `emb` the
  gradient of the output layer *and* of `embedding_lookup`, so every row of `emb` learns, not only
  the rows that were looked up.

**Not differentiable** — the output is a plain tensor without a graph node, so a weight that
reaches the loss *only* through one of these gets no gradient:

| Operation | Why |
|-----------|-----|
| `clone` | a detached deep copy for keeping values (snapshots, `fma_inplace` targets): no gradient flows through it, by design; use `reshape` to the same shape for a differentiable copy |
| `sign`, `step`, `argmax`, `causal_mask` | piecewise constant or index-valued: the gradient is zero anyway |

Until v2.0.0.17 `transpose` recorded no node (and its output did not even carry
`requires_grad`), `concat` of three or more dimensions along `dim > 0` split the gradient as if
along `dim 0`, and `sub`/`mul` gave a broadcast `b` the gradient of the first `b.size` positions
only.  Until v2.0.0.18 `div` recorded no node (a loss behind a division trained nothing), and
`softmax` differentiated over the whole tensor wherever it normalised over the whole tensor (§10).
All of these are fixed; `tests/tensor_gradcheck/run.sh` compares every operation above with
a finite-difference gradient and the forward values with hand-computed references,
`tests/test_tensor_transpose_autograd.aiml` checks the tied layer and
`tests/test_tensor_broadcast_softmax.aiml` the shape rule, `log_softmax` and `div` with exact
values.

## 15. Optimizer: Adam

```yaml
- call: [tensor.adam_step, param, m, v, lr, beta1, beta2, eps, step]
```

| Argument | Type | Description |
|----------|------|-------------|
| `param` | tensor | Parameter to update |
| `m` | tensor | First moment (same shape as param, init to zeros) |
| `v` | tensor | Second moment (same shape as param, init to zeros) |
| `lr` | f32 | Learning rate |
| `beta1` | f32 | First moment decay (typically 0.9) |
| `beta2` | f32 | Second moment decay (typically 0.999) |
| `eps` | f32 | Epsilon for numerical stability (typically 1e-8) |
| `step` | i32 | Current step number (**1-indexed**, for bias correction) |

`step < 1` is an error (§18.1) and leaves the parameter unchanged: the bias correction divides by
`1 - beta^step`, which is 0 for step 0 and turned every parameter into NaN.  `m` and `v` must
have as many elements as `param`.  With `eps = 0` an element that has never had a gradient is
left alone (it was 0/0).  The moments are f32: a gradient whose square leaves the f32 range
(|g| beyond about 1e19, or below 1e-19) no longer updates correctly — clip before the step.

## 16. Persistence

Tensors can be saved to and loaded from AionDB KV stores (persisted to disk via WAL).

```yaml
# Save
- call: [tensor.save, my_tensor, "store_name", "tensor_key"]

# Load
- decl: [t, tensor, { call: [tensor.load, "store_name", "tensor_key"] }]
```

- **No KV handle needed** — the C runtime opens/caches the KV store internally (singleton)
- **Blob format**: `[ndim:i32][shape[0]:i32]...[shape[ndim-1]:i32][float32 data...]`
- Stored via `aiml_db_kv_set_blob` / `aiml_db_kv_get_blob` (binary, not string-serialized)
- Persistence via AionDB WAL (Write-Ahead Log) — survives process restart
- Store is created in `./aiondb/` directory by default

### 16.1 `tensor.bind` and `tensor.kv_evict`

```yaml
# Bind: zero-copy — the tensor's data points directly into the DB blob.
- decl: [w, tensor, { call: [tensor.bind, "store_name", "w_key", [4, 4]] }]
# Evict: drop the in-memory map for a store (the WAL on disk is kept).
- call: [tensor.kv_evict, "store_name"]
```

`tensor.bind` loads a weight in place: reads and writes (including `adam_step`) go straight to the
DB blob, no copy. If the key is absent it is created zero-filled. The requested shape must match the
blob's stored `[ndim][shape…]` header, not merely its byte size — a `[2,3]` blob bound as `[6]` is
refused, because the stored header would be read as data and shift every element.

Edge cases (all report a FATAL and return null rather than hand back wrong data):

- `tensor.load` of a blob whose data section is shorter than the header's shape requires (a
  truncated or corrupt blob) — it does not return a tensor with uninitialised tail.
- `tensor.save` of a **view** (`reshape`, `t.grad`) copies the data out normally. Only a
  `tensor.bind`-bound tensor skips the copy (its data is already the blob); this is tracked by an
  explicit bound flag, not inferred from the view's non-ownership of its data.

**Lifetime caveat.** A bound tensor's data points into the store's memory-mapped WAL. If the map is
grown or compacted (`mremap(MREMAP_MAYMOVE)` past the reserve) the mapping can move, leaving every
previously bound tensor pointing into freed address space. Re-`bind` after any operation that may
grow the store; do not hold a bound tensor across unrelated large writes to the same store.

## 17. Utility

| Function | Description |
|----------|-------------|
| `tensor.print` | `(t, label) -> void` — Print shape and data |
| `tensor.fill` | `(t, val) -> void` — Fill all elements with value |
| `tensor.sha256` | `(t) -> string` — SHA-256 over tensor shape and raw `float32` payload |
| `t.keep` | `-> void` — exempt this tensor from `begin_graph`'s collection (§14.1) |

### 17.1 Reproducible randomness — `tensor.seed`

`tensor.randn` and `tensor.randn_ex` draw from the tensor runtime's **own** generator, not from
libc `rand()`.  It is a fixed splitmix64, so the same seed yields the same numbers in every
process and on every platform — a run can be repeated and compared.

```yaml
- call: [tensor.seed, 42]
- decl: [w_a, tensor, { call: [tensor.randn, 4, 4] }]

- call: [tensor.seed, 42]
- decl: [w_b, tensor, { call: [tensor.randn, 4, 4] }]
# w_a and w_b hold the same numbers
```

- The seed is an integer; any value is accepted.
- The state is **per thread**, so one thread's draws cannot shift another's.  Seed each thread
  that draws.
- Without a `tensor.seed` call the generator starts from a fixed constant, so an unseeded program
  is reproducible too — it is **not** seeded from the clock.
- This generator is for initialisation and noise, **not** for secrets; use `math.random_hex`
  (spec/43_0 §7) for anything security-sensitive.

### Tensor Hashing

`tensor.sha256(t)` computes a deterministic hash for a tensor's structural identity and values.

The hash input contains:

- a fixed runtime format marker
- `ndim`
- total element count
- all shape dimensions
- raw contiguous `float32` payload bytes in tensor storage order

The hash intentionally ignores autograd metadata such as `requires_grad`, gradient buffers, graph node IDs, and ownership flags. This makes it suitable for verifying model weight compatibility and detecting whether two weight tensors contain identical numerical data.

## 18. Implementation Notes

- Backend: OpenBLAS for matmul, pure C for everything else
- Most tensor ops return new tensors (immutable-style); `reshape` shares data, `slice` and `transpose` copy
- Exception: `fma_inplace`, `fma_sq_inplace`, `fma_abs_inplace` mutate the target tensor in-place (zero allocation)
- Autograd graph, no-grad flag, tensor registry and MHA scratch storage are thread-local; reset the current thread's graph with `begin_graph`. Cross-thread tensor ownership and concurrently shared model weights require a separately verified contract.
- No GPU support (CPU only, suitable for small models)
- Max 8 dimensions per tensor

### 18.1 Errors

An argument that does not fit — a shape, a dimension, a size — is an error, never a quiet
fallback: the runtime prints `[AIML] FATAL: tensor.<op>: <what does not fit, with the shapes>` to
stderr and the operation returns `null`.  A `null` passed on to another tensor operation is
reported there again (`argument '<name>' is NULL`), so the first FATAL line names the cause.
Check a result against `null` where a shape comes from data:

```yaml
- decl: [out, tensor, { call: [tensor.add, lhs, rhs] }]
- if:
    condition: { eq: [out, null] }
    then:
      - return: 1
```

Until v2.0.0.18 many of these cases returned a value instead: a clone of the input (`sum`,
`softmax` with a dimension that does not exist), the input handle (`reshape`), zeros (`matmul`,
`cross_entropy`), or numbers read past the end of a buffer (`mean`/`argmax` with a wrong `dim`,
`cross_entropy` with `batch_size` beyond the logits, `embedding_lookup` with `seq_len` beyond the
ids, `layer_norm` with a short `gamma`, `slice` starting behind the dimension).

### 18.2 Numerical behaviour

- All values are f32.  Sums, means, norms and loss totals accumulate in double precision (§8).
- `softmax`, `log_softmax` and the cross-entropy functions subtract the maximum first and are
  stable for logits of any size; `±inf` or `NaN` in the input gives `NaN`.
- `tensor.log` computes `log(x + 1e-10)`: finite at 0, but inexact below about 1e-9 (§10).
- `tensor.argmax` returns the first maximum; a `NaN` only wins at index 0.
- `gelu` uses the tanh approximation; its gradient is 0 or 1 where the tanh saturates.
- `layer_norm` with `eps = 0` on a constant row divides by zero (`NaN`): keep `eps > 0`.
- `tensor.randn` and `tensor.seed` are reproducible per thread (§17.1); `ai.sample_logits` draws
  from its own generator, seeded from the system, and is **not** covered by `tensor.seed`.
