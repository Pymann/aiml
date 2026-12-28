// One coordination method over three edges; compare the machine code of both forms.
#include "classgroup.hpp"
using namespace cg::literals;
struct A { long v = 0; }; struct B { long v = 0; }; struct C { long v = 0; }; struct W { long v = 0; };
template <class Self> struct Sum { long sum() { auto& s = cg::self(this); return s.v + s.see("a"_i).v + s.see("b"_i).v + s.see("c"_i).v; } };
struct Spec { using instances = cg::instances<cg::instance<"a", A>, cg::instance<"b", B>, cg::instance<"c", C>,
    cg::instance<"w", W, cg::sees<"a", "b", "c">, cg::methods<Sum>>>; };
struct Hand : W { A* a; B* b; C* c; long sum() { return v + a->v + b->v + c->v; } };
long sum_group(cg::node<Spec, "w">& w) { return w.sum(); }
long sum_hand(Hand& w) { return w.sum(); }
