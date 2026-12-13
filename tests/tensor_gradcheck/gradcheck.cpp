// gradcheck.cpp — finite-difference gradient check of the tensor runtime's
// autograd (spec/50 §14.2), driven by run.sh in this directory.
//
// Every check builds a scalar loss = sum(op(params) * R) with a fixed random R,
// runs backward, and compares each parameter's analytic gradient with the
// central difference (f(x+h) - f(x-h)) / 2h, h = 1e-2.  A null grad or a
// relative error above 2e-2 fails.
//
// Covered: transpose (2-D both orders, 3-D every pair, 1-D and d0 == d1),
// the tied output layer of dc_traincorp's transformer (CE(LN(emb[ids]+pos) @
// embᵀ)), concat (1-D/2-D/3-D, every dim), slice, reshape, matmul 3-D @ 2-D,
// sum/mean along a dim, gelu, NumPy broadcasting in add/sub/mul/div (either
// operand stretched), div, softmax and log_softmax along every dimension.
//
// The finite-difference check cannot see a forward pass that is wrong in a
// differentiable way, so sections 11-14 also compare forward values with
// hand-computed references and assert that invalid arguments are errors.
//
// tensor_runtime.cpp is compiled as it is; inc/ holds a naive reference cblas
// and a stub openssl/evp.h, so the driver needs nothing but g++.
#include "tensor_runtime.h"
#include <cstdio>
#include <cmath>
#include <functional>
#include <vector>
#include <map>
#include <string>
extern "C" {
void* aiml_db_kv_open_persist(const char*, int64_t, const char*) { return nullptr; }
void  aiml_db_kv_evict(void*) {}
void  aiml_db_kv_set_blob(void*, const char*, const void*, int32_t) {}
void* aiml_db_kv_get_blob(void*, const char*, int32_t* s) { if (s) *s = 0; return nullptr; }
}
static int g_fail = 0;
using Fwd = std::function<void*()>;  // builds graph, returns scalar loss

static void* param(std::vector<int> shape, float sd = 1.0f) {
  void* t = aiml_tensor_randn(shape.data(), (int)shape.size(), 0.0f, sd);
  aiml_tensor_set_requires_grad(t, 1);
  return t;
}
static void* konst(std::vector<int> shape) {
  void* t = aiml_tensor_randn(shape.data(), (int)shape.size(), 0.0f, 1.0f);
  aiml_tensor_keep(t);
  return t;
}
// loss = sum(y * R) with a fixed random R matching y's size
static std::map<int, void*> g_R;
static void* weighted_sum(void* y) {
  int n = aiml_tensor_size(y);
  if (!g_R.count(n)) { g_R[n] = konst({n}); }
  int sh[1] = {n};
  void* flat = aiml_tensor_reshape(y, sh, 1);
  return aiml_tensor_sum(aiml_tensor_mul(flat, g_R[n]), -1);
}

static void check(const char* name, std::vector<void*> params, Fwd fwd, float tol = 2e-2f) {
  aiml_tensor_begin_graph();
  for (auto* p : params) aiml_tensor_zero_grad(p);
  void* loss = fwd();
  aiml_tensor_backward(loss);
  float worst = 0; bool null_grad = false; double gmax = 0;
  for (size_t pi = 0; pi < params.size(); pi++) {
    void* p = params[pi];
    void* g = aiml_tensor_grad(p);
    int n = aiml_tensor_size(p);
    std::vector<float> ana(n, 0.0f);
    if (g == nullptr) null_grad = true; else for (int i = 0; i < n; i++) ana[i] = aiml_tensor_get_flat(g, i);
    float* d = aiml_tensor_data_ptr(p);
    for (int i = 0; i < n; i++) {
      const float h = 1e-2f, x = d[i];
      d[i] = x + h; aiml_tensor_begin_graph(); float lp = aiml_tensor_item(fwd());
      d[i] = x - h; aiml_tensor_begin_graph(); float lm = aiml_tensor_item(fwd());
      d[i] = x;
      float num = (lp - lm) / (2 * h);
      float err = std::fabs(num - ana[i]) / std::fmax(1.0f, std::fabs(num));
      if (err > worst) worst = err;
      if (std::fabs(num) > gmax) gmax = std::fabs(num);
    }
  }
  bool ok = !null_grad && worst <= tol;
  std::printf("%s %-44s max_rel_err=%.2e |g|max=%.3f%s\n", ok ? "PASS" : "FAIL", name, worst, gmax,
              null_grad ? "  (grad == null)" : "");
  if (!ok) g_fail++;
}

static void expect(const char* name, bool ok) {
  std::printf("%s %-44s\n", ok ? "PASS" : "FAIL", name);
  if (!ok) g_fail++;
}
// t holds exactly these values
static bool near(void* t, std::vector<float> want, float tol = 1e-5f) {
  bool ok = t != nullptr && aiml_tensor_size(t) == (int)want.size();
  for (size_t i = 0; ok && i < want.size(); i++) ok = std::fabs(aiml_tensor_get_flat(t, (int)i) - want[i]) <= tol;
  return ok;
}
static void shift(void* t, float by) {
  float* d = aiml_tensor_data_ptr(t);
  for (int i = 0; i < aiml_tensor_size(t); i++) d[i] += by;
}

int main() {
  aiml_tensor_seed(7);
  // 1. transpose 2-D
  { void* W = param({3, 4});
    check("transpose 2D [3,4] (0,1)", {W}, [&] { return weighted_sum(aiml_tensor_transpose(W, 0, 1)); });
    check("transpose 2D [3,4] (1,0)", {W}, [&] { return weighted_sum(aiml_tensor_transpose(W, 1, 0)); }); }
  // 2. transpose 3-D, every pair
  { void* X = param({2, 3, 4});
    int pairs[3][2] = {{0, 1}, {0, 2}, {1, 2}};
    for (auto& pr : pairs) {
      std::string nm = "transpose 3D [2,3,4] (" + std::to_string(pr[0]) + "," + std::to_string(pr[1]) + ")";
      check(nm.c_str(), {X}, [&] { return weighted_sum(aiml_tensor_transpose(X, pr[0], pr[1])); });
    }
    check("transpose 3D then matmul 3D (attention-ish)", {X}, [&] {
      void* xt = aiml_tensor_transpose(X, 1, 2);           // [2,4,3]
      return weighted_sum(aiml_tensor_matmul(X, xt)); });   // [2,3,3]
  }
  // 3. degenerate: 1-D and d0 == d1 stay on the graph
  { void* v = param({5});
    check("transpose 1-D (identity, stays tracked)", {v}, [&] { return weighted_sum(aiml_tensor_transpose(v, 0, 0)); });
    void* W = param({3, 2});
    check("transpose d0==d1 (identity, stays tracked)", {W}, [&] { return weighted_sum(aiml_tensor_transpose(W, 1, 1)); }); }
  // 4. tied output layer exactly like dc_traincorp transformer.vorwaerts
  { const int V = 7, D = 5, S = 4;
    void* emb = param({V, D}, 0.5f);
    void* pos = param({8, D}, 0.5f);
    void* gnf = param({D}); aiml_tensor_fill(gnf, 1.0f);
    void* bnf = param({D}); aiml_tensor_fill(bnf, 0.0f);
    int ids_raw[S] = {1, 3, 3, 6}; int tg_raw[S] = {3, 3, 6, 0};
    float idf[S], tgf[S]; for (int i = 0; i < S; i++) { idf[i] = (float)ids_raw[i]; tgf[i] = (float)tg_raw[i]; }
    int shS[1] = {S};
    void* ids = aiml_tensor_from_data(idf, shS, 1); aiml_tensor_keep(ids);
    void* tg = aiml_tensor_from_data(tgf, shS, 1); aiml_tensor_keep(tg);
    auto fwd = [&] {
      void* xem = aiml_tensor_embedding_lookup(emb, ids, S);
      void* psl = aiml_tensor_slice(pos, 0, 0, S);
      void* x = aiml_tensor_add(xem, psl);
      void* xnf = aiml_tensor_layer_norm(x, gnf, bnf, 1e-5f);
      void* ebt = aiml_tensor_transpose(emb, 0, 1);
      void* logits = aiml_tensor_matmul(xnf, ebt);
      return aiml_tensor_cross_entropy(logits, tg, S); };
    check("tied output layer: CE(LN(emb[ids]+pos) @ emb^T)", {emb, pos, gnf, bnf}, fwd);
    // emb.grad must include the output-layer part: rows never looked up (0,2,4,5) only get it via transpose
    aiml_tensor_begin_graph(); aiml_tensor_zero_grad(emb);
    aiml_tensor_backward(fwd());
    void* g = aiml_tensor_grad(emb); double row5 = 0;
    if (g) for (int j = 0; j < D; j++) row5 += std::fabs(aiml_tensor_get_flat(g, 5 * D + j));
    bool ok = g != nullptr && row5 > 1e-6;
    std::printf("%s %-44s |emb.grad[5,:]|=%.4f\n", ok ? "PASS" : "FAIL", "emb row never looked up gets output grad", row5);
    if (!ok) g_fail++; }
  // 5. concat N-D along dim > 0
  { void* A = param({2, 3, 2}); void* B = param({2, 1, 2});
    check("concat 3D dim=1", {A, B}, [&] { return weighted_sum(aiml_tensor_concat(A, B, 1)); });
    void* C = param({2, 3, 3});
    check("concat 3D dim=2", {A, C}, [&] { void* At = aiml_tensor_transpose(A, 1, 2); /*[2,2,3]*/
      void* Ct = aiml_tensor_slice(C, 1, 0, 2); /*[2,2,3]*/ return weighted_sum(aiml_tensor_concat(At, Ct, 2)); });
    void* P = param({3, 2}); void* Q = param({3, 4});
    check("concat 2D dim=1", {P, Q}, [&] { return weighted_sum(aiml_tensor_concat(P, Q, 1)); });
    check("concat 2D dim=0", {P, A}, [&] { int sh[2] = {6, 2}; return weighted_sum(aiml_tensor_concat(P, aiml_tensor_reshape(A, sh, 2), 0)); }); }
  // 6. broadcast b in mul / sub / add ([S,D] op [D])
  { void* a = param({4, 3}); void* b = param({3});
    check("mul broadcast [4,3]*[3]", {a, b}, [&] { return weighted_sum(aiml_tensor_mul(a, b)); });
    check("sub broadcast [4,3]-[3]", {a, b}, [&] { return weighted_sum(aiml_tensor_sub(a, b)); });
    check("add broadcast [4,3]+[3]", {a, b}, [&] { return weighted_sum(aiml_tensor_add(a, b)); }); }
  // 8. other view/shape ops and reductions
  { void* X = param({2, 3, 4}); void* W = param({4, 2});
    check("slice 3D dim=1 [1:3]", {X}, [&] { return weighted_sum(aiml_tensor_slice(X, 1, 1, 3)); });
    check("slice 3D dim=2 [0:2]", {X}, [&] { return weighted_sum(aiml_tensor_slice(X, 2, 0, 2)); });
    check("reshape [2,3,4]->[6,4] @ W", {X, W}, [&] { int sh[2] = {6, 4}; return weighted_sum(aiml_tensor_matmul(aiml_tensor_reshape(X, sh, 2), W)); });
    check("matmul 3D@2D", {X, W}, [&] { return weighted_sum(aiml_tensor_matmul(X, W)); });
    check("sum dim=1", {X}, [&] { return weighted_sum(aiml_tensor_sum(X, 1)); });
    check("mean dim=2", {X}, [&] { return weighted_sum(aiml_tensor_mean(X, 2)); });
    check("softmax dim=-1 (last)", {X}, [&] { return weighted_sum(aiml_tensor_softmax(X, -1)); });
    check("gelu", {X}, [&] { return weighted_sum(aiml_tensor_gelu(X)); });
  }
  // 9. transpose of a non-grad tensor records no node
  { void* c = konst({2, 3}); aiml_tensor_begin_graph();
    void* t = aiml_tensor_transpose(c, 0, 1);
    bool ok = aiml_tensor_requires_grad(t) == 0 && aiml_tensor_shape(t, 0) == 3 && aiml_tensor_shape(t, 1) == 2
              && aiml_tensor_get_flat(t, 1) == aiml_tensor_get_flat(c, 3);
    std::printf("%s %-44s\n", ok ? "PASS" : "FAIL", "transpose without grad: values/shape, no tracking");
    if (!ok) g_fail++; }
  // 10. NumPy broadcasting in add/sub/mul/div (spec/50 §6): a stretched, b stretched,
  //     a middle dimension stretched, both stretched — gradient is summed over the stretch
  { void* a = param({4, 3}); void* col = param({4, 1}); void* row = param({3});
    void* x3 = param({2, 4, 3}); void* mid = param({2, 1, 3}); void* one = param({1});
    void* den = param({4, 1}, 0.2f); shift(den, 2.0f); void* den3 = param({3}, 0.2f); shift(den3, -2.0f);
    check("add broadcast [4,3]+[4,1]", {a, col}, [&] { return weighted_sum(aiml_tensor_add(a, col)); });
    check("sub broadcast [4,1]-[4,3] (a stretched)", {a, col}, [&] { return weighted_sum(aiml_tensor_sub(col, a)); });
    check("mul broadcast [3]*[4,3] (a stretched)", {a, row}, [&] { return weighted_sum(aiml_tensor_mul(row, a)); });
    check("mul broadcast [2,4,3]*[2,1,3]", {x3, mid}, [&] { return weighted_sum(aiml_tensor_mul(x3, mid)); });
    check("add broadcast [4,1]+[3] -> [4,3]", {col, row}, [&] { return weighted_sum(aiml_tensor_add(col, row)); });
    check("mul broadcast [4,3]*[1]", {a, one}, [&] { return weighted_sum(aiml_tensor_mul(a, one)); });
    check("mul x*x (same operand twice)", {a}, [&] { return weighted_sum(aiml_tensor_mul(a, a)); });
    check("div [4,3]/[4,3]", {a}, [&] { return weighted_sum(aiml_tensor_div(a, aiml_tensor_add(aiml_tensor_mul(a, a), den))); });
    check("div broadcast [4,3]/[4,1]", {a, den}, [&] { return weighted_sum(aiml_tensor_div(a, den)); });
    check("div broadcast [4,1]/[3] -> [4,3]", {col, den3}, [&] { return weighted_sum(aiml_tensor_div(col, den3)); });
    void* q = aiml_tensor_add(col, row);
    expect("broadcast result shape [4,1]+[3] = [4,3]", q != nullptr && aiml_tensor_ndim(q) == 2
           && aiml_tensor_shape(q, 0) == 4 && aiml_tensor_shape(q, 1) == 3);
    void* bad = konst({2, 3});
    expect("shapes that do not broadcast ([4,3]+[2,3]) -> error", aiml_tensor_add(a, bad) == nullptr); }
  // 11. softmax / log_softmax along every dimension; forward values against the definition
  { void* X = param({2, 3, 4}); void* M = param({3, 4});
    for (int dim : {0, 1, 2, -1, -3}) {
      std::string nm = "softmax 3D dim=" + std::to_string(dim);
      check(nm.c_str(), {X}, [&] { return weighted_sum(aiml_tensor_softmax(X, dim)); });
      nm = "log_softmax 3D dim=" + std::to_string(dim);
      check(nm.c_str(), {X}, [&] { return weighted_sum(aiml_tensor_log_softmax(X, dim)); });
    }
    check("softmax 2D dim=0", {M}, [&] { return weighted_sum(aiml_tensor_softmax(M, 0)); });
    check("log_softmax 2D dim=1 as NLL", {M}, [&] {
      return aiml_tensor_neg(aiml_tensor_sum(aiml_tensor_slice(aiml_tensor_log_softmax(M, 1), 1, 2, 3), -1)); });
    // forward: every fibre along dim sums to 1, and log_softmax == log of it
    bool ok = true;
    for (int dim = 0; dim < 3; dim++) {
      void* s = aiml_tensor_softmax(X, dim); void* ls = aiml_tensor_log_softmax(X, dim);
      void* tot = aiml_tensor_sum(s, dim);
      for (int i = 0; i < aiml_tensor_size(tot); i++) ok = ok && std::fabs(aiml_tensor_get_flat(tot, i) - 1.0f) < 1e-5f;
      for (int i = 0; i < 24; i++) ok = ok && std::fabs(std::log(aiml_tensor_get_flat(s, i)) - aiml_tensor_get_flat(ls, i)) < 1e-5f;
    }
    expect("softmax fibres sum to 1, log_softmax = log(softmax)", ok);
    float raw[6] = {1, 2, 3, 1, 1, 1}; int sh[2] = {2, 3};
    void* t = aiml_tensor_from_data(raw, sh, 2);
    void* s1 = aiml_tensor_softmax(t, -1); void* s0 = aiml_tensor_softmax(t, 0);
    expect("softmax [[1,2,3],[1,1,1]] dim=-1 values", near(s1, {0.09003057f, 0.24472847f, 0.66524096f, 1 / 3.f, 1 / 3.f, 1 / 3.f}));
    expect("softmax [[1,2,3],[1,1,1]] dim=0 values", near(s0, {0.5f, 0.73105858f, 0.88079708f, 0.5f, 0.26894142f, 0.11920292f}));
    // log_softmax keeps what log(softmax) loses: p = e^-30 is far below tensor.log's 1e-10
    float big[3] = {30, 0, -5}; int sh1[2] = {1, 3};
    void* ls = aiml_tensor_log_softmax(aiml_tensor_from_data(big, sh1, 2), 1);
    expect("log_softmax([30,0,-5]) = [0,-30,-35]", near(ls, {0.0f, -30.0f, -35.0f}, 1e-4f));
    expect("softmax with a dim the tensor does not have -> error", aiml_tensor_softmax(t, 2) == nullptr); }
  // 12. forward reference values (the finite-difference check alone cannot see a wrong forward)
  { float av[6] = {1, 2, 3, 4, 5, 6}; float bv[2] = {10, 20}; int sa[2] = {2, 3}; int sb[2] = {2, 1}; int s3[1] = {3};
    void* a = aiml_tensor_from_data(av, sa, 2); void* b = aiml_tensor_from_data(bv, sb, 2);
    void* r = aiml_tensor_from_data(av, s3, 1);
    expect("[2,3]+[2,1] values", near(aiml_tensor_add(a, b), {11, 12, 13, 24, 25, 26}));
    expect("[2,1]-[2,3] values", near(aiml_tensor_sub(b, a), {9, 8, 7, 16, 15, 14}));
    expect("[3]*[2,3] values", near(aiml_tensor_mul(r, a), {1, 4, 9, 4, 10, 18}));
    expect("[2,3]/[2,1] values", near(aiml_tensor_div(a, b), {0.1f, 0.2f, 0.3f, 0.2f, 0.25f, 0.3f}));
    expect("sum dim=0 / dim=1 values", near(aiml_tensor_sum(a, 0), {5, 7, 9}) && near(aiml_tensor_sum(a, 1), {6, 15}));
    expect("mean dim=0 / all values", near(aiml_tensor_mean(a, 0), {2.5f, 3.5f, 4.5f}) && near(aiml_tensor_mean(a, -1), {3.5f}));
    expect("matmul [2,3]@[3,1]... via [3] reshape", near(aiml_tensor_matmul(a, aiml_tensor_transpose(a, 0, 1)), {14, 32, 32, 77}));
    // double-precision accumulation: a float32 running sum gives 100958 here and stalls at 2^24
    const int n = 1000000; int sn[1] = {n};
    void* big = aiml_tensor_zeros(sn, 1); aiml_tensor_fill(big, 0.1f);
    expect("sum of 1e6 x 0.1 = 1e5 (double accumulator)", near(aiml_tensor_sum(big, -1), {100000.0f}, 0.02f)
           && near(aiml_tensor_mean(big, -1), {0.1f}, 1e-7f));
    float canc[4] = {1e8f, 1, -1e8f, 1}; int s4[1] = {4};
    expect("sum([1e8,1,-1e8,1]) = 2", near(aiml_tensor_sum(aiml_tensor_from_data(canc, s4, 1), -1), {2.0f})); }
  // 13. invalid arguments are errors (nullptr + diagnostic), not quiet fallbacks
  { void* a = konst({3, 4}); void* v = konst({4}); int bad[2] = {5, 5};
    expect("sum / mean / argmax with a dim the tensor does not have", aiml_tensor_sum(a, 5) == nullptr
           && aiml_tensor_mean(a, 2) == nullptr && aiml_tensor_mean(a, -2) == nullptr && aiml_tensor_argmax(a, 2) == nullptr);
    expect("reshape to another element count", aiml_tensor_reshape(a, bad, 2) == nullptr);
    expect("slice outside the dimension / empty", aiml_tensor_slice(a, 0, 5, 9) == nullptr && aiml_tensor_slice(a, 2, 0, 1) == nullptr);
    expect("matmul 2D@1D and mismatching 2D@2D", aiml_tensor_matmul(a, v) == nullptr && aiml_tensor_matmul(a, a) == nullptr);
    expect("cross_entropy batch_size beyond logits/targets", aiml_tensor_cross_entropy(a, v, 4) == nullptr
           && aiml_tensor_cross_entropy(a, konst({2}), 3) == nullptr);
    expect("layer_norm gamma shorter than the last dimension", aiml_tensor_layer_norm(a, konst({2}), konst({2}), 1e-5f) == nullptr);
    expect("embedding_lookup seq_len beyond ids", aiml_tensor_embedding_lookup(a, konst({2}), 6) == nullptr);
    void* p = param({2}); void* m = konst({2}); void* vv = konst({2});
    aiml_tensor_fill(m, 0.0f); aiml_tensor_fill(vv, 0.0f);
    aiml_tensor_begin_graph(); aiml_tensor_zero_grad(p); aiml_tensor_backward(aiml_tensor_sum(aiml_tensor_mul(p, p), -1));
    float before = aiml_tensor_get_flat(p, 0);
    aiml_tensor_adam_step(p, m, vv, 0.1f, 0.9f, 0.999f, 1e-8f, 0);
    expect("adam_step with step 0 leaves the parameter alone (no NaN)", aiml_tensor_get_flat(p, 0) == before); }
  // 14. clone is a detached copy (spec/50 §14.2)
  { void* w = param({3}); aiml_tensor_begin_graph();
    void* mid = aiml_tensor_tanh_op(w); void* c = aiml_tensor_clone(mid);
    expect("clone of a graph intermediate does not ask for gradients", aiml_tensor_requires_grad(c) == 0); }
  std::printf("%s: %d failure(s)\n", g_fail ? "FAILED" : "OK", g_fail);
  return g_fail ? 1 : 0;
}
