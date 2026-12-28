# Class groups in C++20

A header-only C++20 version of AIML's `classgroup` ([spec/58](../../spec/58_classgroups.md)).
AIML synthesizes one subclass per instance in the compiler. Here class templates do it, with no
macros, no code generator and no run-time registry.

```cpp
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
cg::group<MatchSpec> rt({"/var/lib/match"});
rt["match"_i].play("bolt", "bob");
```

| AIML | C++ |
|---|---|
| `instances:` `class` / `instance` | `cg::instance<"name", Class, ...>` |
| `sees: [a, sub.b]` | `cg::sees<"a", "sub.b">`, used as `self.see("a"_i)` |
| `sees: [a:Iface]` | `cg::sees_as<"a", Iface>` |
| `constructor:` | `cg::construct<&params::member, 42, cg::text<"x">>` (a real constructor) |
| `methods:` / `groupmethods:` | `cg::methods<Mixin>`, a class template in any header |
| `on_wired` | a mixin method `void on_wired()` |
| `requires:` / port binding | `cg::ports<cg::port<...>>` / `cg::bind<"port", "instance">` |
| `subgroups:`, `export:` | `cg::subgroups<...>`, `cg::exports<...>` |
| `groupinterface:` | `cg::contract<cg::exported<"name", Iface>...>`, `cg::ref`, `cg::owner` |

Differences from AIML:

- An edge is a type, not a pointer member. An instance with edges holds one pointer to its group.
- Only the instance's own coordination methods can follow its edges.
- C++ checks a coordination method when it is instantiated. Instantiate the mixins explicitly, as
  `example/runtime.cpp` does, to check all of them.
- A method that collides with a base-class method is an error where it is called, not where the
  group is defined.
- A mixin that implements an interface must not follow an edge in its constructor or destructor.
  The library cannot check that.
- Additional: `cg::sees_v`, `cg::reaches_v` and `cg::acyclic_v` for architecture rules in a
  `static_assert`. They cover subgroups (`"fx.effects"`) and follow port bindings. `cg::to_dot`
  emits a diagram.

`make` builds and runs the example, `make dot` prints its architecture graph, `make bench` runs the
benchmark and `make clean` removes the build. `make test` (or `./run_tests.sh [compiler...]`) builds
and runs the tests and the example, and checks that each
program in `tests/fail` is rejected with the diagnostic named in its first line. Tested with
GCC 13.3, GCC 14.2 and Clang 18.1. MSVC is untested. Measurements: `bench/`.
