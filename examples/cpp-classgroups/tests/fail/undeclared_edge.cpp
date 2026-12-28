// EXPECT: does not declare a `sees` edge
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
template <class S> struct M { void go() { cg::self(this).see("a"_i).hit(); } };
struct Spec { using instances = cg::instances<cg::instance<"a", A>, cg::instance<"b", B, cg::methods<M>>>; };
int main() { cg::group<Spec> g; g["b"_i].go(); }
