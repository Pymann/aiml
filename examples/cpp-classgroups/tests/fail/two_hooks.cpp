// EXPECT: define on_wired
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
template <class S> struct M { void on_wired() {} };
template <class S> struct N { void on_wired() {} };
struct Spec { using instances = cg::instances<cg::instance<"a", A, cg::methods<M, N>>>; };
int main() { cg::group<Spec> g; (void)g; }
