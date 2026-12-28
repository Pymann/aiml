// EXPECT: target is no instance or port
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
struct Child { using instances = cg::instances<cg::instance<"x", A>, cg::instance<"y", B>>; using exports = cg::exports<"x">; };
struct Spec { using instances = cg::instances<cg::instance<"b", B, cg::sees<"c.y">>>;using subgroups = cg::subgroups<cg::subgroup<"c", Child>>; };
int main() { cg::group<Spec> g; (void)g; }
