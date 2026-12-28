// EXPECT: target is no instance or port
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
struct Spec { using instances = cg::instances<cg::instance<"a", A>, cg::instance<"b", B, cg::sees<"aa">>>; };
int main() { cg::group<Spec> g; (void)g; }
