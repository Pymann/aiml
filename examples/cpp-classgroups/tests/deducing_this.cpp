// C++23: with an explicit object parameter a mixin needs no Self parameter.
#include "classgroup.hpp"
#include <cstdio>
using namespace cg::literals;
struct Log { int n = 0; };
struct Work { int k = 2; };
struct RunMethods {
    int run(this auto& self) { self.see("log"_i).n += self.k; return self.see("log"_i).n; }
};
template <class> using Run = RunMethods;
struct Spec {
    using instances = cg::instances<cg::instance<"log", Log>,
                                    cg::instance<"work", Work, cg::sees<"log">, cg::methods<Run>>>;
};
int main() {
    cg::group<Spec> g;
    g["work"_i].run();
    if (g["work"_i].run() != 4) return 1;
    std::puts("PASS deducing_this");
}
