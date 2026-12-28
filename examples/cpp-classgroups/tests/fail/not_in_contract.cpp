// EXPECT: not part of this contract
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
struct F : Iface { void f() override {} };
using C = cg::contract<cg::exported<"a", Iface>>;
struct Spec { using instances = cg::instances<cg::instance<"a", F>, cg::instance<"b", B>>; };
int main() { cg::group<Spec> g; cg::ref<C> r(g); r["b"_i]; }
