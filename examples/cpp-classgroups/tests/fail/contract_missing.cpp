// EXPECT: does not satisfy a contract
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
using C = cg::contract<cg::exported<"a", Iface>>;
struct Spec { using instances = cg::instances<cg::instance<"a", A>>; using implements = cg::implements<C>; };
int main() { cg::group<Spec> g; (void)g; }
