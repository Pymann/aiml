// EXPECT: does not implement the interface
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
template <class S> struct M { void go() { cg::self(this).see("a"_i).f(); } };
struct Spec { using instances = cg::instances<cg::instance<"a", A>, cg::instance<"b", B, cg::sees_as<"a", Iface>, cg::methods<M>>>; };
int main() { cg::group<Spec> g; g["b"_i].go(); }
