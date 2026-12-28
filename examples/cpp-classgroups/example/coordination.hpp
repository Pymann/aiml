// Coordination methods.  Each needs its own instance AND its siblings.  They name
// siblings only by role, so this header includes neither the services nor the
// group, and match <-> combat is no include cycle.
#pragma once
#include "classgroup.hpp"
#include <string>

using namespace cg::literals;

template <class Self>
struct EffectCoordination {
    int resolve(const std::string& card) {
        auto& self = cg::self(this);
        int damage = self.see("cards"_i).power(card);
        if (self.see("triggers"_i).take()) damage += 1;
        self.record(card + ":" + std::to_string(damage));
        return damage;
    }
};

template <class Self>
struct MatchCoordination {
    void resolve_top(const std::string& target) {
        auto& self = cg::self(this);
        self.hurt(target, self.see("fx.effects"_i).resolve(self.pop()));
    }
    // match -> combat ...
    void play(const std::string& card, const std::string& target) {
        auto& self = cg::self(this);
        self.push(card);
        self.see("combat"_i).pass_priority(target);
        self.see("combat"_i).pass_priority(target);
    }
};

template <class Self>
struct CombatCoordination {
    // ... and combat -> match: a cycle, and a harmless one.
    void pass_priority(const std::string& target) {
        auto& self = cg::self(this);
        if (!self.pass()) return;
        while (!self.see("match"_i).empty()) self.see("match"_i).resolve_top(target);
    }
};
