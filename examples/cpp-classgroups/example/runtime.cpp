#include "runtime.hpp"

template struct MatchCoordination<cg::node<MatchSpec, "match">>;
template struct CombatCoordination<cg::node<MatchSpec, "combat">>;
template struct EffectCoordination<cg::node<EffectSpec, "effects">>;
