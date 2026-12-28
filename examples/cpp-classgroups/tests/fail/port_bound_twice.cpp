// EXPECT: port is bound twice
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
struct Child { using ports = cg::ports<cg::port<"p", A>>; using instances = cg::instances<cg::instance<"x", B>>; };
struct Spec { using instances = cg::instances<cg::instance<"a", A>>;using subgroups = cg::subgroups<cg::subgroup<"c", Child, cg::bind<"p", "a">, cg::bind<"p", "a">>>; };
int main() { cg::group<Spec> g; (void)g; }
