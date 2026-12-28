// EXPECT: must not have data members
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
template <class S> struct M { int state = 0; };
struct Spec { using instances = cg::instances<cg::instance<"a", A, cg::methods<M>>>; };
int main() { cg::group<Spec> g; (void)g; }
