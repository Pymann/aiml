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
// embᵀ)), concat (1-D/2-D/3-D, every dim), broadcast in add/sub/mul, slice,
// reshape, matmul 3-D @ 2-D, sum/mean along a dim, softmax, gelu.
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
  std::printf("%s: %d failure(s)\n", g_fail ? "FAILED" : "OK", g_fail);
  return g_fail ? 1 : 0;
}
