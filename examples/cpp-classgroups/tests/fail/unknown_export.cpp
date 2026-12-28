// EXPECT: exports names no instance
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
struct Spec { using instances = cg::instances<cg::instance<"a", A>>; using exports = cg::exports<"z">; };
int main() { cg::group<Spec> g; (void)g; }
