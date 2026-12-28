// EXPECT: no such instance
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
struct Spec { using instances = cg::instances<cg::instance<"a", A>, cg::instance<"b", B>>; };
static_assert(cg::reaches_v<cg::group<Spec>, "a", "zz">);
int main() {}
