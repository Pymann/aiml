#include "tensor_runtime.h"
#include <cstdio>
#include <cmath>
#include <cstring>
#include <functional>
#include <vector>
#include <map>
#include <string>
#include <thread>
#include <limits>
// Minimal in-memory KV so the persistence paths (save/load/bind) actually run under the
// sanitizers.  get_blob hands back a stable pointer into the stored bytes, which is what
// tensor.bind needs (it writes through it).
#include <unordered_map>
namespace { std::unordered_map<std::string, std::string> g_kv; }
extern "C" {
void* aiml_db_kv_open_persist(const char*, int64_t, const char*) { return &g_kv; }
void  aiml_db_kv_evict(void*) {}
void  aiml_db_kv_set_blob(void*, const char* k, const void* b, int32_t n) {
    g_kv[k] = std::string(static_cast<const char*>(b), static_cast<size_t>(n));
}
void* aiml_db_kv_get_blob(void*, const char* k, int32_t* s) {
    auto it = g_kv.find(k);
    if (it == g_kv.end()) { if (s) { *s = 0; } return nullptr; }
    if (s) { *s = static_cast<int32_t>(it->second.size()); }
    return it->second.data();
}
}
using Fwd = std::function<void*()>;
static void* T(std::vector<int> s, std::vector<float> d) { return aiml_tensor_from_data(d.data(), s.data(), (int)s.size()); }
static void* param(std::vector<int> shape, float sd = 1.0f) {
  void* t = aiml_tensor_randn(shape.data(), (int)shape.size(), 0.0f, sd);
  aiml_tensor_set_requires_grad(t, 1); return t; }
static void* konst(std::vector<int> shape) {
  void* t = aiml_tensor_randn(shape.data(), (int)shape.size(), 0.0f, 1.0f); aiml_tensor_keep(t); return t; }
static std::map<int, void*> g_R;
static void* wsum(void* y) {
  int n = aiml_tensor_size(y);
  if (!g_R.count(n)) g_R[n] = konst({n});
  int sh[1] = {n};
  return aiml_tensor_sum(aiml_tensor_mul(aiml_tensor_reshape(y, sh, 1), g_R[n]), -1);
}
static void check(const char* name, std::vector<void*> params, Fwd fwd, float tol = 2e-2f, float h = 1e-2f) {
  aiml_tensor_begin_graph();
  for (auto* p : params) aiml_tensor_zero_grad(p);
  void* loss = fwd();
  aiml_tensor_backward(loss);
  float worst = 0; bool null_grad = false;
  for (void* p : params) {
    void* g = aiml_tensor_grad(p);
    int n = aiml_tensor_size(p);
    std::vector<float> ana(n, 0.0f);
    if (!g) null_grad = true; else for (int i = 0; i < n; i++) ana[i] = aiml_tensor_get_flat(g, i);
    float* d = aiml_tensor_data_ptr(p);
    for (int i = 0; i < n; i++) {
      float x = d[i];
      d[i] = x + h; aiml_tensor_begin_graph(); double lp = aiml_tensor_item(fwd());
      d[i] = x - h; aiml_tensor_begin_graph(); double lm = aiml_tensor_item(fwd());
      d[i] = x;
      float num = (float)((lp - lm) / (2 * h));
      float err = std::fabs(num - ana[i]) / std::fmax(1.0f, std::fabs(num));
      if (err > worst) worst = err;
    }
  }
  bool ok = !null_grad && worst <= tol;
  std::printf("%s %-50s max_rel_err=%.2e%s\n", ok ? "PASS" : "FAIL", name, worst, null_grad ? " (grad null)" : "");
}
static void pr(const char* n, void* t) { if (!t) { std::printf("%s: NULL\n", n); return; }
  std::printf("%s: [", n); for (int i = 0; i < aiml_tensor_ndim(t); i++) std::printf("%s%d", i?",":"", aiml_tensor_shape(t, i));
  std::printf("] "); for (int i = 0; i < aiml_tensor_size(t) && i < 12; i++) std::printf("%g ", aiml_tensor_get_flat(t, i)); std::printf("\n"); }

int main(int argc, char** argv) {
  std::string t = argc > 1 ? argv[1] : "";
  aiml_tensor_seed(3);
  if (t == "grad") {
    { void* x = param({3, 8}); void* wq = param({8,8},0.4f), *wk = param({8,8},0.4f), *wv = param({8,8},0.4f), *wo = param({8,8},0.4f);
      check("fused_mha [S,E] 2 heads", {x, wq, wk, wv, wo}, [&]{ return wsum(aiml_tensor_fused_mha(x, wq, wk, wv, wo, 2, 8)); }, 2e-2f, 1e-2f); }
    { void* x = param({2, 3, 4}); void* wq = param({4,4},0.4f), *wk = param({4,4},0.4f), *wv = param({4,4},0.4f), *wo = param({4,4},0.4f);
      check("fused_mha [B,S,E] 2 heads", {x, wq, wk, wv, wo}, [&]{ return wsum(aiml_tensor_fused_mha(x, wq, wk, wv, wo, 2, 4)); }); }
    { void* x = param({2, 3, 5}); void* g = param({5}), *b = param({5});
      check("layer_norm x,gamma,beta", {x, g, b}, [&]{ return wsum(aiml_tensor_layer_norm(x, g, b, 1e-5f)); }); }
    { void* l = param({4, 5}); void* tg = T({4}, {0, 3, -1, 4}); aiml_tensor_keep(tg); void* w = T({4}, {0.5f, 2, 1, 3}); aiml_tensor_keep(w);
      check("cross_entropy (one masked)", {l}, [&]{ return aiml_tensor_cross_entropy(l, tg, 4); });
      check("weighted_cross_entropy", {l}, [&]{ return aiml_tensor_weighted_cross_entropy(l, tg, w, 4); }); }
    { void* a = param({2,3,4}), *b = param({2,4,2});
      check("matmul 3D@3D", {a, b}, [&]{ return wsum(aiml_tensor_matmul(a, b)); }); }
    { void* a = param({5}), *b = param({5});
      check("matmul dot", {a, b}, [&]{ return wsum(aiml_tensor_matmul(a, b)); }); }
    { void* a = param({3,4});
      check("tanh", {a}, [&]{ return wsum(aiml_tensor_tanh_op(a)); });
      check("exp", {a}, [&]{ return wsum(aiml_tensor_exp(a)); });
      check("relu", {a}, [&]{ return wsum(aiml_tensor_relu(a)); });
      check("abs", {a}, [&]{ return wsum(aiml_tensor_abs(a)); });
      check("mul_scalar/neg", {a}, [&]{ return wsum(aiml_tensor_neg(aiml_tensor_mul_scalar(a, 1.7f))); });
      check("x*x (same operand)", {a}, [&]{ return wsum(aiml_tensor_mul(a, a)); });
      check("x/x+x-x", {a}, [&]{ return wsum(aiml_tensor_sub(aiml_tensor_add(aiml_tensor_div(a, a), a), a)); });
      check("log(exp)", {a}, [&]{ return wsum(aiml_tensor_log_op(aiml_tensor_exp(a))); });
      check("mean all", {a}, [&]{ return aiml_tensor_mean(aiml_tensor_mul(a,a), -1); }); }
    { void* w = param({6, 3}); void* ids = T({2,2}, {1, 5, 1, 0}); aiml_tensor_keep(ids);
      check("embedding batched (dup ids)", {w}, [&]{ return wsum(aiml_tensor_embedding_lookup(w, ids, 0)); }); }
    { void* a = param({3,4});  // reshape view used twice + original
      check("reshape view + source both used", {a}, [&]{ int sh[2] = {4,3}; void* v = aiml_tensor_reshape(a, sh, 2);
            return aiml_tensor_add(wsum(v), wsum(aiml_tensor_mul(a, a))); }); }
  }
  else if (t == "twoloss") {
    // shared trunk h = w*x ; L1 = sum(h), L2 = sum(2h). true dL1/dw = x, dL2/dw = 2x, total 3x
    void* w = param({1}); aiml_tensor_set_flat(w, 0, 1.0f);
    void* x = T({1}, {5}); aiml_tensor_keep(x);
    aiml_tensor_begin_graph();
    void* h = aiml_tensor_mul(w, x);
    void* L1 = aiml_tensor_sum(h, -1);
    void* L2 = aiml_tensor_sum(aiml_tensor_mul_scalar(h, 2.0f), -1);
    aiml_tensor_backward(L1);
    aiml_tensor_backward(L2);
    std::printf("two backward() on one graph: grad=%g (expected 15 = 5 + 10)\n", aiml_tensor_get_flat(aiml_tensor_grad(w), 0));
    // same loss twice
    aiml_tensor_begin_graph(); aiml_tensor_zero_grad(w);
    void* L = aiml_tensor_sum(aiml_tensor_mul(w, x), -1);
    aiml_tensor_backward(L); aiml_tensor_backward(L);
    std::printf("backward(L) twice: grad=%g (expected 10 by accumulation rule)\n", aiml_tensor_get_flat(aiml_tensor_grad(w), 0));
  }
  else if (t == "mask") {
    void* m = aiml_tensor_causal_mask(4);
    for (int i = 0; i < 4; i++) { aiml_tensor_begin_graph(); void* m2 = aiml_tensor_causal_mask(4);
      std::printf("iter %d same=%d v=%g\n", i, m2 == m, aiml_tensor_get_flat(m2, 1)); }
  }
  else if (t == "dfree1") {  // ephemeral collected, then freed by user, then begin_graph
    void* a = param({4}); aiml_tensor_begin_graph();
    void* x = aiml_tensor_add(a, a);
    aiml_tensor_begin_graph();          // x -> pending_free
    aiml_tensor_free(x);                // explicit free / scope drop of a model field
    aiml_tensor_begin_graph();          // frees again
    std::printf("no crash\n");
  }
  else if (t == "dfree2") {  // runtime frees first, user frees later
    int sh[1] = {4}; void* z = aiml_tensor_zeros(sh, 1);
    for (int i = 0; i < 4; i++) aiml_tensor_begin_graph();
    aiml_tensor_free(z);
    std::printf("no crash\n");
  }
  else if (t == "freebeforebackward") {
    void* a = param({4}); aiml_tensor_begin_graph();
    void* x = aiml_tensor_add(a, a); void* y = aiml_tensor_sum(x, -1);
    aiml_tensor_free(x);
    aiml_tensor_backward(y);
    std::printf("no crash\n");
  }
  else if (t == "ones0") { int sh[2] = {3, 0}; void* z = aiml_tensor_zeros(sh, 2); std::printf("zeros -> %p\n", z); void* o = aiml_tensor_ones(sh, 2); std::printf("ones -> %p\n", o); }
  else if (t == "nullin") { int sh[2] = {3, 0}; void* z = aiml_tensor_zeros(sh, 2); std::printf("size -> %d\n", aiml_tensor_size(z)); }
  else if (t == "mhastack") {
    int S = atoi(argv[2]), E = 8; void* x = param({S, E}, 0.1f); void* wq = param({E,E},0.1f), *wk = param({E,E},0.1f), *wv = param({E,E},0.1f), *wo = param({E,E},0.1f);
    aiml_tensor_begin_graph();
    void* y = aiml_tensor_sum(aiml_tensor_fused_mha(x, wq, wk, wv, wo, 2, E), -1);
    std::printf("forward ok %g\n", aiml_tensor_item(y)); std::fflush(stdout);
    aiml_tensor_backward(y); std::printf("backward ok\n");
  }
  else if (t == "xthread") {
    aiml_tensor_arena_init(1);
    void* a = param({4});
    void* x = nullptr;
    std::thread th([&]{ aiml_tensor_arena_init(1); aiml_tensor_begin_graph(); x = aiml_tensor_add(a, a); });
    th.join();
    std::printf("worker result read on main: %g\n", aiml_tensor_get_flat(x, 0));
  }
  else if (t == "viewfree") {
    int sh[1] = {6}; void* a = aiml_tensor_zeros(sh, 1); aiml_tensor_keep(a);
    int s2[2] = {2,3}; void* v = aiml_tensor_reshape(a, s2, 2); aiml_tensor_keep(v);
    aiml_tensor_free(a);
    std::printf("view read after source free: %g\n", aiml_tensor_get_flat(v, 0));
  }
  else if (t == "arenaview") {
    aiml_tensor_arena_init(1);
    void* a = param({4}); aiml_tensor_begin_graph();
    void* x = aiml_tensor_add(a, a);    // arena data
    aiml_tensor_set_requires_grad(x, 0); // nothing
    float before = aiml_tensor_get_flat(x, 0);
    aiml_tensor_begin_graph();          // arena reset, x pending (struct alive, data recycled)
    void* y = aiml_tensor_mul_scalar(a, 100.0f);
    std::printf("x[0] before=%g after next graph=%g (y[0]=%g)\n", before, aiml_tensor_get_flat(x, 0), aiml_tensor_get_flat(y, 0));
  }
  else if (t == "misc") {
    // same size different shape
    pr("[3,1]+[1,3]", aiml_tensor_add(T({3,1},{1,2,3}), T({1,3},{10,20,30})));
    pr("[2,3]*[3,2]", aiml_tensor_mul(T({2,3},{1,2,3,4,5,6}), T({3,2},{1,2,3,4,5,6})));
    pr("[2,2]+[4]", aiml_tensor_add(T({2,2},{1,2,3,4}), T({4},{10,20,30,40})));
    // log
    pr("log(0), log(1e-12), log(-1)", aiml_tensor_log_op(T({3},{0, 1e-12f, -1})));
    // softmax edge
    pr("softmax(-inf,-inf)", aiml_tensor_softmax(T({2},{-INFINITY,-INFINITY}), -1));
    pr("softmax(1e30,-1e30,0)", aiml_tensor_softmax(T({3},{1e30f,-1e30f,0}), -1));
    pr("softmax(0,-inf)", aiml_tensor_softmax(T({2},{0,-INFINITY}), -1));
    pr("log_softmax(0,-inf)", aiml_tensor_log_softmax(T({2},{0,-INFINITY}), -1));
    pr("softmax(inf,0)", aiml_tensor_softmax(T({2},{INFINITY,0}), -1));
    // layer_norm big mean
    { std::vector<float> d(8); for (int i = 0; i < 8; i++) d[i] = 1e6f + i; int sh[1]={8}; 
      pr("layer_norm(1e6+i)", aiml_tensor_layer_norm(T({8}, d), aiml_tensor_ones(sh,1), aiml_tensor_zeros(sh,1), 1e-5f));
      std::vector<float> e(8); for (int i = 0; i < 8; i++) e[i] = i;
      pr("layer_norm(i)     ", aiml_tensor_layer_norm(T({8}, e), aiml_tensor_ones(sh,1), aiml_tensor_zeros(sh,1), 1e-5f)); }
    // CE with out-of-range label
    pr("CE target=7 of 3 classes", aiml_tensor_cross_entropy(T({1,3},{1,2,3}), T({1},{7}), 1));
    pr("CE target=2.9 (truncates to 2)", aiml_tensor_cross_entropy(T({1,3},{1,2,3}), T({1},{2.9f}), 1));
    pr("CE target=-0.5 (truncates to 0)", aiml_tensor_cross_entropy(T({1,3},{1,2,3}), T({1},{-0.5f}), 1));
    pr("CE huge logits", aiml_tensor_cross_entropy(T({1,3},{1e30f,-1e30f,0}), T({1},{1}), 1));
    pr("embedding id 16777217", T({1},{16777217.0f}));
    // weighted CE negative weights
    pr("wCE weights (1,-1)", aiml_tensor_weighted_cross_entropy(T({2,2},{1,2,3,1}), T({2},{0,0}), T({2},{1,-1}), 2));
    pr("wCE weights (2,-1)", aiml_tensor_weighted_cross_entropy(T({2,2},{1,2,3,1}), T({2},{0,0}), T({2},{2,-1}), 2));
    // gelu
    pr("gelu(-1e20, 1e20, -10, 10)", aiml_tensor_gelu(T({4},{-1e20f,1e20f,-10,10})));
    // argmax nan
    std::printf("argmax(1,nan,3)=%d argmax(nan,1,3)=%d\n", aiml_tensor_argmax_scalar(T({3},{1,NAN,3})), aiml_tensor_argmax_scalar(T({3},{NAN,1,3})));
    // transpose negative dim, slice negative
    pr("transpose(-1,-2)", aiml_tensor_transpose(T({2,3},{1,2,3,4,5,6}), -1, -2));
    pr("slice start=-1", aiml_tensor_slice(T({4},{1,2,3,4}), 0, -1, 4));
    pr("concat dim -1", aiml_tensor_concat(T({1,2},{1,2}), T({1,2},{3,4}), -1));
    pr("sum dim -2 of 2D", aiml_tensor_sum(T({2,2},{1,2,3,4}), -2));
    // randn stats
    { int sh[1] = {1000000}; void* r = aiml_tensor_randn(sh, 1, 0, 1); double s=0,s2=0,s3=0,s4=0,mx=0; float* d = aiml_tensor_data_ptr(r);
      for (int i = 0; i < 1000000; i++) { s+=d[i]; s2+=d[i]*d[i]; s3+=d[i]*d[i]*d[i]; s4+=(double)d[i]*d[i]*d[i]*d[i]; if (fabs(d[i])>mx) mx=fabs(d[i]); }
      std::printf("randn 1e6: mean=%.4f var=%.4f skew=%.4f kurt=%.4f max|x|=%.3f\n", s/1e6, s2/1e6, s3/1e6, s4/1e6, mx);
      double c=0; for (int i = 0; i+1 < 1000000; i++) c += d[i]*d[i+1]; std::printf("lag1 corr=%.5f\n", c/1e6); }
    // adam big/small grads
    { void* p = param({3}); int sh[1]={3}; void* m = aiml_tensor_zeros(sh,1), *v = aiml_tensor_zeros(sh,1); void* g = T({3},{1e-25f, 1e25f, 1.0f});
      float b0 = aiml_tensor_get_flat(p,0), b1 = aiml_tensor_get_flat(p,1), b2 = aiml_tensor_get_flat(p,2);
      aiml_tensor_adam_step_with_grad(p, m, v, g, 0.1f, 0.9f, 0.999f, 1e-8f, 1);
      std::printf("adam step deltas for g=1e-25,1e25,1: %g %g %g (ideal -0.1 each for scale-invariant Adam, eps aside)\n", aiml_tensor_get_flat(p,0)-b0, aiml_tensor_get_flat(p,1)-b1, aiml_tensor_get_flat(p,2)-b2); }
    // slice start precision
    std::printf("float(16777217)=%.1f\n", (double)(float)16777217);
    // no_grad nesting
    { void* a = param({2}); aiml_tensor_no_grad_begin(); aiml_tensor_no_grad_begin(); aiml_tensor_no_grad_end();
      void* y = aiml_tensor_add(a, a); std::printf("nested no_grad: inner end re-enables grad -> requires_grad=%d (expected 0)\n", aiml_tensor_requires_grad(y)); aiml_tensor_no_grad_end(); }
    // reshape under no_grad
    { void* a = param({2}); aiml_tensor_no_grad_begin(); int sh[2]={1,2}; void* v = aiml_tensor_reshape(a, sh, 2); aiml_tensor_no_grad_end();
      std::printf("reshape under no_grad: requires_grad=%d\n", aiml_tensor_requires_grad(v)); }
  }
  else if (t == "frozen") {
    void* w = param({4}); aiml_tensor_set_requires_grad(w, 0);   // freeze
    for (int i = 0; i < 4; i++) aiml_tensor_begin_graph();
    std::printf("frozen weight after 4 begin_graph: %g\n", aiml_tensor_get_flat(w, 0));
  }
  else if (t == "gradheld") {
    void* w = param({4}); aiml_tensor_begin_graph(); aiml_tensor_backward(aiml_tensor_sum(w, -1));
    void* g = aiml_tensor_grad(w);
    for (int i = 0; i < 3; i++) aiml_tensor_begin_graph();
    std::printf("held grad view: %g\n", aiml_tensor_get_flat(g, 0));
  }
  else if (t == "saveload") {
    float d[6] = {1,2,3,4,5,6}; int sh[2]={2,3};
    void* w = aiml_tensor_from_data(d, sh, 2);
    aiml_tensor_save(w, "store", "w");
    void* r = aiml_tensor_load("store", "w");
    std::printf("saveload: ok=%d r0=%g r5=%g\n", r!=nullptr, r?aiml_tensor_get_flat(r,0):-1, r?aiml_tensor_get_flat(r,5):-1);
  }
  else if (t == "saveview") {
    // save() on a view used to no-op (owns_data=0 mistaken for DB-bound); it must now write (T6).
    float d[6] = {1,2,3,4,5,6}; int sh[2]={2,3};
    void* w = aiml_tensor_from_data(d, sh, 2);
    int s2[1]={6}; void* v = aiml_tensor_reshape(w, s2, 1);
    aiml_tensor_save(v, "store", "v");
    void* r = aiml_tensor_load("store", "v");
    std::printf("saveview: wrote=%d r0=%g r5=%g\n", r!=nullptr, r?aiml_tensor_get_flat(r,0):-1, r?aiml_tensor_get_flat(r,5):-1);
  }
  else if (t == "loadshort") {
    // a blob with a valid [ndim=1, shape=6] header but only 2 of 6 floats: load must refuse.
    int hdr[2] = {1, 6}; char blob[sizeof(hdr) + 2*sizeof(float)]; std::memset(blob, 0, sizeof(blob));
    std::memcpy(blob, hdr, sizeof(hdr));
    void* kv = aiml_db_kv_open_persist("store", 0, nullptr);
    aiml_db_kv_set_blob(kv, "short", blob, (int)sizeof(blob));
    void* r = aiml_tensor_load("store", "short");
    std::printf("loadshort: r_is_null=%d (expect 1)\n", r==nullptr);
  }
  else if (t == "bindshape") {
    // blob stored as [2,3]; binding it as [6] must be refused (size matched but header differs);
    // binding with the true [2,3] must read 1..6 exactly.
    float d[6] = {1,2,3,4,5,6}; int sh[2]={2,3};
    void* w = aiml_tensor_from_data(d, sh, 2);
    aiml_tensor_save(w, "store", "p");
    int s6[1]={6}; void* b = aiml_tensor_bind("store", "p", s6, 1);
    int s23[2]={2,3}; void* b2 = aiml_tensor_bind("store", "p", s23, 2);
    std::printf("bindshape: wrong_is_null=%d b2_0=%g b2_5=%g\n", b==nullptr,
                b2?aiml_tensor_get_flat(b2,0):-1, b2?aiml_tensor_get_flat(b2,5):-1);
  }
  return 0;
}
