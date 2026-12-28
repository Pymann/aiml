// EXPECT: ambiguous|multiple base classes
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
template <class S> struct M { void hit() {} };
struct Spec { using instances = cg::instances<cg::instance<"a", A, cg::methods<M>>>; };
int main() { cg::group<Spec> g; g["a"_i].hit(); }
