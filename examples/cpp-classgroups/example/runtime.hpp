// The architecture of the match subsystem, in one place and checked by the compiler.
#pragma once
#include "coordination.hpp"
#include "services.hpp"

struct EffectSpec {
    using ports     = cg::ports<cg::port<"cards", CardService>>;   // supplied by the parent
    using instances = cg::instances<
        cg::instance<"effects",  EffectProcessor, cg::sees<"cards", "triggers">,
                                                  cg::methods<EffectCoordination>>,
        cg::instance<"triggers", TriggerManager>>;
    using exports   = cg::exports<"effects", "triggers">;
};

struct MatchSpec {
    struct params { std::string db_dir; };
    using instances = cg::instances<
        cg::instance<"cards",  CardService,    cg::construct<&params::db_dir>>,
        cg::instance<"match",  MatchService,   cg::sees<"fx.effects", "combat">,
                                               cg::methods<MatchCoordination>>,
        cg::instance<"combat", CombatPriority, cg::sees<"match">,
                                               cg::methods<CombatCoordination>>>;
    using subgroups = cg::subgroups<cg::subgroup<"fx", EffectSpec, cg::bind<"cards", "cards">>>;
    using exports   = cg::exports<"match", "fx">;
};
using MatchRuntime = cg::group<MatchSpec>;

// Architecture rules, as compile-time tests:
static_assert(!cg::reaches_v<MatchRuntime, "cards", "match">, "services stay below coordinators");
static_assert(cg::reaches_v<MatchRuntime, "combat", "cards">);   // match -> fx.effects -> port

// Compile the coordination bodies once, in runtime.cpp.
extern template struct MatchCoordination<cg::node<MatchSpec, "match">>;
extern template struct CombatCoordination<cg::node<MatchSpec, "combat">>;
extern template struct EffectCoordination<cg::node<EffectSpec, "effects">>;
