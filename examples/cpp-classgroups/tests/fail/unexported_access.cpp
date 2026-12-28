// EXPECT: not exported by the group
#include "classgroup.hpp"
using namespace cg::literals;
struct A { int v = 0; void hit() {} };
struct B { int v = 0; };
struct Iface { virtual void f() = 0; };
struct Spec { using instances = cg::instances<cg::instance<"a", A>, cg::instance<"b", B>>; using exports = cg::exports<"b">; };
int main() { cg::group<Spec> g; g["a"_i].v = 1; }
