#include "runtime.hpp"
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--dot") {
        std::cout << cg::to_dot<MatchRuntime>("MatchRuntime");
        return 0;
    }
    MatchRuntime rt({"/var/lib/match"});
    rt["fx.triggers"_i].arm(1);
    rt["match"_i].play("bolt", "bob");   // 3, plus 1 from the armed trigger
    rt["match"_i].play("bear", "bob");   // 2
    std::cout << "bob: " << rt["match"_i].life("bob") << '\n';
    for (const auto& line : rt["fx.effects"_i].log()) std::cout << line << '\n';
    return rt["match"_i].life("bob") == 14 ? 0 : 1;
}
