#include "classgroup.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
using namespace cg::literals;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

// --- wiring: base method + sibling, same instance as the container's ---
struct CombatLog { int count = 0; void note(int n) { count += n; } int total() const { return count; } };
struct DamageResolver { int base = 0; int raw() const { return base; } };
template <class Self> struct Apply {
    int apply(int amount) {
        auto& self = cg::self(this);
        const int dmg = self.raw() + amount;
        self.see("log"_i).note(dmg);
        return dmg;
    }
    int logged() const { return cg::self(this).see("log"_i).total(); }
};
struct CombatSpec {
    using instances = cg::instances<
        cg::instance<"log", CombatLog>,
        cg::instance<"resolver", DamageResolver, cg::sees<"log">, cg::methods<Apply>>>;
};
using Combat = cg::group<CombatSpec>;
static_assert(sizeof(cg::node<CombatSpec, "log">) == sizeof(CombatLog));
static_assert(!std::is_copy_constructible_v<Combat> && !std::is_move_constructible_v<Combat>);
static_assert(cg::sees_v<Combat, "resolver", "log"> && !cg::sees_v<Combat, "log", "resolver">);
static_assert(cg::acyclic_v<Combat>);

void wiring() {
    Combat rt;
    rt["resolver"_i].base = 5;
    CHECK(rt["resolver"_i].apply(3) == 8);
    CHECK(rt["log"_i].total() == 8);
    const Combat& c = rt;
    CHECK(c["resolver"_i].logged() == 8);
    static_assert(std::is_const_v<std::remove_reference_t<decltype(c["log"_i])>>);
}

// --- a cycle whose two ends call each other's coordination methods ---
struct Alpha { int val = 0; };
struct Beta { int val = 0; int base_b() const { return val; } };
template <class Self> struct AlphaM { int grp_a() { return cg::self(this).see("beta"_i).grp_b() + 1; } };
template <class Self> struct BetaM {
    int grp_b() { return cg::self(this).base_b() + 10; }
    int cross_b() { return cg::self(this).see("alpha"_i).grp_a(); }
};
struct CycleSpec {
    using instances = cg::instances<
        cg::instance<"alpha", Alpha, cg::sees<"beta">, cg::methods<AlphaM>>,
        cg::instance<"beta", Beta, cg::sees<"alpha">, cg::methods<BetaM>>>;
};
static_assert(!cg::acyclic_v<cg::group<CycleSpec>>);
static_assert(cg::reaches_v<cg::group<CycleSpec>, "alpha", "alpha">);
void cycle() {
    cg::group<CycleSpec> g;
    g["beta"_i].val = 100;
    CHECK(g["alpha"_i].grp_a() == 111);
    CHECK(g["beta"_i].cross_b() == 111);
}

// --- params, literals, non-default-constructible and immovable bases, lifetimes ---
std::vector<std::string> trace;
enum class Kind { mem, file };
struct Store {
    const std::string dir, tag; const int size; const Kind kind;
    Store(const std::string& d, const char* t, int s, Kind k) : dir(d), tag(t), size(s), kind(k) { trace.push_back("+" + tag); }
    Store(const Store&) = delete;
    ~Store() { trace.push_back("-" + tag); }
};
struct Reader { std::string seen; };
template <class Self> struct ReaderM {
    void on_wired() { auto& s = cg::self(this); s.seen = s.see("b"_i).dir + "/" + s.see("b"_i).tag; trace.push_back("wired"); }
};
struct ParamSpec {
    struct params { std::string dir; };
    using instances = cg::instances<
        cg::instance<"reader", Reader, cg::sees<"b">, cg::methods<ReaderM>>,
        cg::instance<"a", Store, cg::construct<&params::dir, cg::text<"a">, 1, Kind::mem>>,
        cg::instance<"b", Store, cg::construct<&params::dir, cg::text<"b">, 2, Kind::file>>>;
};
void construction() {
    trace.clear();
    {
        cg::group<ParamSpec> g({"/db"});
        CHECK(g["reader"_i].seen == "/db/b");
        CHECK(g["b"_i].size == 2 && g["b"_i].kind == Kind::file);
    }
    CHECK((trace == std::vector<std::string>{"+a", "+b", "wired", "-b", "-a"}));
}

// --- subgroups, exports, ports; hooks of a ported child run after binding ---
struct Cards { int n; explicit Cards(int k) : n(k) {} int card_count() const { return n; } };
struct Effects { int at_wire = -1; };
struct Triggers { int fired = 0; };
template <class Self> struct EffectsM {
    void on_wired() { auto& s = cg::self(this); s.at_wire = s.see("cards"_i).card_count(); }
    int run() { auto& s = cg::self(this); s.see("triggers"_i).fired++; return s.see("cards"_i).card_count() * 2; }
};
struct EffectSpec {
    struct params { int unused; };
    using ports = cg::ports<cg::port<"cards", Cards>>;
    using instances = cg::instances<
        cg::instance<"effects", Effects, cg::sees<"cards", "triggers">, cg::methods<EffectsM>>,
        cg::instance<"triggers", Triggers>>;
    using exports = cg::exports<"effects">;
};
struct Match { int wired_with = -1; };
template <class Self> struct MatchM {
    void on_wired() { auto& s = cg::self(this); s.wired_with = s.see("fx.effects"_i).at_wire; }
    int play() { return cg::self(this).see("fx.effects"_i).run() + 1; }
};
struct ServerSpec {
    struct params { int cards; };
    using instances = cg::instances<
        cg::instance<"match", Match, cg::sees<"fx.effects">, cg::methods<MatchM>>,
        cg::instance<"cards", Cards, cg::construct<&params::cards>>>;
    using subgroups = cg::subgroups<
        cg::subgroup<"fx", EffectSpec, cg::bind<"cards", "cards">, cg::construct<&params::cards>>>;
};
struct OuterSpec {
    using instances = cg::instances<cg::instance<"top", Match>>;
    using subgroups = cg::subgroups<cg::subgroup<"srv", ServerSpec, cg::construct<21>>>;
};
static_assert(!std::is_default_constructible_v<cg::group<EffectSpec>>);  // open port
// Architecture rules look through subgroups and port bindings.
static_assert(cg::sees_v<cg::group<ServerSpec>, "match", "fx.effects">);
static_assert(cg::sees_v<cg::group<ServerSpec>, "fx.effects", "cards">);   // via the port
static_assert(cg::reaches_v<cg::group<ServerSpec>, "match", "cards">);
static_assert(cg::reaches_v<cg::group<ServerSpec>, "match", "fx.triggers">);
static_assert(!cg::reaches_v<cg::group<ServerSpec>, "cards", "match">);
static_assert(!cg::reaches_v<cg::group<ServerSpec>, "fx.triggers", "fx.effects">);
static_assert(cg::acyclic_v<cg::group<ServerSpec>>);
static_assert(cg::reaches_v<cg::group<OuterSpec>, "srv.match", "srv.cards">);
static_assert(!cg::reaches_v<cg::group<OuterSpec>, "top", "srv.cards">);
static_assert(!cg::reaches_v<cg::group<EffectSpec>, "effects", "effects">);  // unbound port

// A cycle that exists only through a port: hub -> in.leaf -> (port) -> hub.
struct Hub { int v = 1; };
struct Leaf { int v = 2; };
template <class Self> struct HubM { int down() { return cg::self(this).see("in.leaf"_i).v; } };
template <class Self> struct LeafM { int up() { return cg::self(this).see("up"_i).v; } };
struct InnerSpec {
    using ports = cg::ports<cg::port<"up", Hub>>;
    using instances = cg::instances<cg::instance<"leaf", Leaf, cg::sees<"up">, cg::methods<LeafM>>>;
};
struct LoopSpec {
    using instances = cg::instances<cg::instance<"hub", Hub, cg::sees<"in.leaf">, cg::methods<HubM>>>;
    using subgroups = cg::subgroups<cg::subgroup<"in", InnerSpec, cg::bind<"up", "hub">>>;
};
static_assert(!cg::acyclic_v<cg::group<LoopSpec>>);
static_assert(cg::reaches_v<cg::group<LoopSpec>, "hub", "hub">);
static_assert(cg::acyclic_v<cg::group<InnerSpec>>);
void nesting() {
    cg::group<ServerSpec> g({21});
    CHECK(g["match"_i].wired_with == 21);
    CHECK(g["match"_i].play() == 43);
    CHECK(g["fx"_i]["effects"_i].at_wire == 21);
    cg::group<LoopSpec> loop;
    CHECK(loop["hub"_i].down() == 2 && loop["in.leaf"_i].up() == 1);
    cg::group<OuterSpec> o;
    CHECK(o["srv.fx.effects"_i].run() == 42);
    CHECK(o["srv.match"_i].play() == 43);
}

// --- interfaces: from the base class, and from a mixin ---
struct Logger { virtual void log(int) = 0; virtual ~Logger() = default; };
struct Resolver { virtual int resolve() = 0; virtual ~Resolver() = default; };
struct RealLogger : Logger { int sum = 0; void log(int v) override { sum += v; } };
struct MockLogger : Logger { int calls = 0; void log(int) override { ++calls; } };
struct Core { int state = 4; };
template <class Self> struct ResolverM : Resolver {
    int resolve() override { auto& s = cg::self(this); s.see("logi"_i).log(s.state); return s.state--; }
};
struct Loop {};
template <class Self> struct LoopM {
    int all() { int n = 0; while (cg::self(this).see("core"_i).resolve() > 1) ++n; return n; }
};
template <class L> struct AppSpec {
    using instances = cg::instances<
        cg::instance<"logi", L>,
        cg::instance<"core", Core, cg::sees_as<"logi", Logger>, cg::methods<ResolverM>>,
        cg::instance<"loop", Loop, cg::sees_as<"core", Resolver>, cg::methods<LoopM>>>;
};
void interfaces() {
    cg::group<AppSpec<RealLogger>> prod;
    cg::group<AppSpec<MockLogger>> test;
    CHECK(prod["loop"_i].all() == 3 && prod["logi"_i].sum == 10);
    CHECK(test["loop"_i].all() == 3 && test["logi"_i].calls == 4);
}

// --- contracts ---
struct Registry { virtual int push(const std::string&) = 0; virtual ~Registry() = default; };
struct Codec { virtual std::string encode(const std::string&) = 0; virtual ~Codec() = default; };
struct HttpRegistry : Registry { int n = 0; int push(const std::string& s) override { return n += int(s.size()); } ~HttpRegistry() { trace.push_back("~http"); } };
struct NullRegistry : Registry { int push(const std::string&) override { return 0; } };
struct TarCodec : Codec { std::string encode(const std::string& s) override { return "tar:" + s; } };
struct Cache {};
using LayerStore = cg::contract<cg::exported<"registry", Registry>, cg::exported<"codec", Codec>>;
struct HttpStoreSpec {
    using instances = cg::instances<cg::instance<"registry", HttpRegistry>, cg::instance<"codec", TarCodec>, cg::instance<"cache", Cache>>;
    using implements = cg::implements<LayerStore>;
};
struct MockStoreSpec {
    using instances = cg::instances<cg::instance<"codec", TarCodec>, cg::instance<"registry", NullRegistry>>;
};
int publish(cg::ref<LayerStore> s) { return s["registry"_i].push(s["codec"_i].encode("layer")); }
template <cg::satisfies<LayerStore> G> int publish_static(G& s) { return s["registry"_i].push(s["codec"_i].encode("layer")); }
static_assert(!cg::satisfies<Combat, LayerStore>);
void contracts() {
    cg::group<HttpStoreSpec> http; cg::group<MockStoreSpec> mock;
    CHECK(publish(http) == 9 && publish(mock) == 0 && publish_static(http) == 18);
    trace.clear();
    {
        std::vector<cg::owner<LayerStore>> all;
        all.push_back(cg::make<LayerStore, cg::group<HttpStoreSpec>>());
        all.push_back(cg::make<LayerStore, cg::group<MockStoreSpec>>());
        CHECK(publish(all[0]) == 9 && publish(all[1]) == 0);
    }
    CHECK(trace == std::vector<std::string>{"~http"});
}

// --- a throwing hook unwinds the instances ---
struct Thrower {};
template <class Self> struct ThrowM { void on_wired() { throw 7; } };
struct ThrowSpec {
    struct params { std::string dir; };
    using instances = cg::instances<
        cg::instance<"s", Store, cg::construct<&params::dir, cg::text<"s">, 0, Kind::mem>>,
        cg::instance<"t", Thrower, cg::methods<ThrowM>>>;
};
void throwing() {
    trace.clear();
    bool caught = false;
    try { cg::group<ThrowSpec> g({"x"}); } catch (int) { caught = true; }
    CHECK(caught && (trace == std::vector<std::string>{"+s", "-s"}));
}

void graph() {
    const auto d = cg::to_dot<cg::group<ServerSpec>>("server");
    CHECK(d.find("\"match\" -> \"fx.effects\";") != d.npos);
    CHECK(d.find("\"fx.cards\" -> \"cards\" [style=dashed];") != d.npos);
}

int main() {
    wiring(); cycle(); construction(); nesting(); interfaces(); contracts(); throwing(); graph();
    std::puts("PASS basic");
}
