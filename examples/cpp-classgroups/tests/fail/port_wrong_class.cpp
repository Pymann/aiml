// EXPECT: does not have the port's class
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
struct Child { using ports = cg::ports<cg::port<"p", A>>; using instances = cg::instances<cg::instance<"x", B>>; };
struct Spec { using instances = cg::instances<cg::instance<"b", B>>;using subgroups = cg::subgroups<cg::subgroup<"c", Child, cg::bind<"p", "b">>>; };
int main() { cg::group<Spec> g; (void)g; }
