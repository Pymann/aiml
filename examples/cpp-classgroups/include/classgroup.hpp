// classgroup.hpp - class groups for C++20.
//
// A class group describes one cluster of collaborating objects in one place:
// which instances exist, which sibling each instance may use (`sees`), and which
// coordination methods an instance gains because it lives in this group.  The
// participating classes stay ordinary classes that know nothing about the group.
//
// The concept comes from the AIML language (spec/58_classgroups.md).  AIML needs
// compiler support for it; here the C++ template machinery does the same work.
//
// SPDX-License-Identifier: MIT
#ifndef CLASSGROUP_HPP
#define CLASSGROUP_HPP

#include <array>
#include <concepts>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace cg {

// ---------------------------------------------------------------- names ------

template <std::size_t N>
struct fixed_string {
    char data[N]{};
    constexpr fixed_string() = default;
    constexpr fixed_string(const char (&text)[N]) {
        for (std::size_t i = 0; i < N; ++i) data[i] = text[i];
    }
    constexpr std::string_view view() const { return {data, N - 1}; }
};

template <fixed_string S>
struct name_t {};

inline namespace literals {
template <fixed_string S>
consteval name_t<S> operator""_i() {
    return {};
}
}  // namespace literals

// ----------------------------------------------------------- vocabulary ------

/// Siblings an instance may use: "inst", "port" or "subgroup.inst".
template <fixed_string... Targets>
struct sees {};

/// One edge that only exposes the interface `Iface` of its target.
template <fixed_string Target, class Iface>
struct sees_as {};

/// Constructor arguments: pointers to members of `Spec::params`, or constants.
template <auto... Args>
struct construct {};

/// A string constant as a constructor argument: construct<text<"cas">>.
template <fixed_string S>
inline constexpr name_t<S> text{};

/// Coordination methods: class templates over the final instance type.
template <template <class> class... Mixins>
struct methods {};

template <fixed_string Name, class Base, class... Options>
struct instance {};
template <class... Instances>
struct instances {};

template <fixed_string Name, class Base>
struct port {};
template <class... Ports>
struct ports {};

/// Binds port `Port` of a subgroup to the parent's instance `Source`.
template <fixed_string Port, fixed_string Source>
struct bind {};
template <fixed_string Name, class Spec, class... Options>
struct subgroup {};
template <class... Subgroups>
struct subgroups {};

template <fixed_string... Names>
struct exports {};

template <fixed_string Name, class Iface>
struct exported {};
/// The outside of a group: exported names and the interface behind each.
template <class... Exported>
struct contract {};
template <class... Contracts>
struct implements {};

struct no_params {};

template <class Spec>
class group;
template <class Spec, fixed_string Name>
class node;

// ------------------------------------------------------------ internals ------

namespace detail {

inline constexpr std::size_t npos = static_cast<std::size_t>(-1);

template <std::size_t N>
constexpr std::size_t find(const std::array<std::string_view, N>& names, std::string_view name) {
    for (std::size_t i = 0; i < N; ++i)
        if (names[i] == name) return i;
    return npos;
}

template <std::size_t N>
constexpr bool unique(const std::array<std::string_view, N>& names) {
    for (std::size_t i = 0; i < N; ++i)
        for (std::size_t j = i + 1; j < N; ++j)
            if (names[i] == names[j]) return false;
    return true;
}

template <std::size_t A, std::size_t B>
constexpr auto concat(const std::array<std::string_view, A>& a,
                      const std::array<std::string_view, B>& b) {
    std::array<std::string_view, A + B> out{};
    for (std::size_t i = 0; i < A; ++i) out[i] = a[i];
    for (std::size_t i = 0; i < B; ++i) out[A + i] = b[i];
    return out;
}

// Written out: GCC 13 with -fsanitize=undefined rejects string_view::find here.
constexpr std::size_t find_dot(std::string_view n) {
    for (std::size_t i = 0; i < n.size(); ++i)
        if (n[i] == '.') return i;
    return npos;
}
template <fixed_string S>
inline constexpr std::size_t dot = find_dot(S.view());
template <fixed_string S>
inline constexpr bool dotted = dot<S> != npos;

template <fixed_string S>
consteval auto head_of() {
    fixed_string<dot<S> + 1> out;
    for (std::size_t i = 0; i < dot<S>; ++i) out.data[i] = S.data[i];
    return out;
}
template <fixed_string S>
consteval auto tail_of() {
    fixed_string<sizeof(S.data) - dot<S> - 1> out;
    for (std::size_t i = 0; i + 1 < sizeof(out.data); ++i) out.data[i] = S.data[dot<S> + 1 + i];
    return out;
}

#if defined(__has_builtin)
#if __has_builtin(__type_pack_element)
#define CG_PACK_ELEMENT
#endif
#endif
#if defined(CG_PACK_ELEMENT)
template <std::size_t I, class... Ts>
using at = __type_pack_element<I, Ts...>;
#else
template <std::size_t I, class... Ts>
using at = std::tuple_element_t<I, std::tuple<Ts...>>;
#endif

// --- options of an instance or subgroup ---

template <class Option>
struct edge_names {
    static constexpr std::array<std::string_view, 0> value{};
};
template <fixed_string... T>
struct edge_names<sees<T...>> {
    static constexpr std::array<std::string_view, sizeof...(T)> value{T.view()...};
};
template <fixed_string T, class I>
struct edge_names<sees_as<T, I>> {
    static constexpr std::array<std::string_view, 1> value{T.view()};
};

template <class... Os>
constexpr auto all_edges() {
    constexpr std::size_t total = (std::size_t{0} + ... + edge_names<Os>::value.size());
    std::array<std::string_view, total> out{};
    [[maybe_unused]] std::size_t k = 0;
    ([&] { for (auto n : edge_names<Os>::value) out[k++] = n; }(), ...);
    return out;
}

// The interface named by a sees_as<Target, Iface>, or void for a plain edge.
template <fixed_string Target, class... Os>
struct edge_interface { using type = void; };
template <fixed_string Target, class O, class... Os>
struct edge_interface<Target, O, Os...> : edge_interface<Target, Os...> {};
template <fixed_string Target, class I, class... Os>
struct edge_interface<Target, sees_as<Target, I>, Os...> { using type = I; };

template <class... Os>
struct construct_of { using type = construct<>; };
template <class O, class... Os>
struct construct_of<O, Os...> : construct_of<Os...> {};
template <auto... A, class... Os>
struct construct_of<construct<A...>, Os...> { using type = construct<A...>; };

template <class... Os>
struct methods_of { using type = methods<>; };
template <class O, class... Os>
struct methods_of<O, Os...> : methods_of<Os...> {};
template <template <class> class... M, class... Os>
struct methods_of<methods<M...>, Os...> { using type = methods<M...>; };

template <class O> inline constexpr bool is_construct = false;
template <auto... A> inline constexpr bool is_construct<construct<A...>> = true;
template <class O> inline constexpr bool is_methods = false;
template <template <class> class... M> inline constexpr bool is_methods<methods<M...>> = true;
template <class O> inline constexpr bool is_sees = false;
template <fixed_string... T> inline constexpr bool is_sees<sees<T...>> = true;
template <fixed_string T, class I> inline constexpr bool is_sees<sees_as<T, I>> = true;
template <class O> inline constexpr bool is_bind = false;
template <fixed_string P, fixed_string S> inline constexpr bool is_bind<bind<P, S>> = true;

template <class T>
struct entry;
template <fixed_string Name, class Base, class... Os>
struct entry<instance<Name, Base, Os...>> {
    static_assert((... && (is_construct<Os> || is_methods<Os> || is_sees<Os>)),
                  "classgroup: unknown option on an instance");
    static_assert((0 + ... + int(is_construct<Os>)) <= 1 && (0 + ... + int(is_methods<Os>)) <= 1,
                  "classgroup: construct<> and methods<> may appear once per instance");
    static constexpr auto name = Name;
    using base = Base;
    static constexpr auto edges = all_edges<Os...>();
    using construct_t = typename construct_of<Os...>::type;
    using methods_t = typename methods_of<Os...>::type;
    template <fixed_string Target>
    using interface = typename edge_interface<Target, Os...>::type;
};

template <class B> struct bind_names;
template <fixed_string P, fixed_string S>
struct bind_names<bind<P, S>> {
    static constexpr auto port = P;
    static constexpr auto source = S;
};
template <class O> struct as_bind { using type = std::tuple<>; };
template <fixed_string P, fixed_string S>
struct as_bind<bind<P, S>> { using type = std::tuple<bind_names<bind<P, S>>>; };

template <class... Bs>
constexpr std::array<std::string_view, sizeof...(Bs)> bound_ports(std::tuple<Bs...>*) {
    return {Bs::port.view()...};
}

template <fixed_string Name, class Spec, class... Os>
struct entry<subgroup<Name, Spec, Os...>> {
    static_assert((... && (is_construct<Os> || is_bind<Os>)),
                  "classgroup: unknown option on a subgroup");
    static constexpr auto name = Name;
    using spec = Spec;
    using construct_t = typename construct_of<Os...>::type;
    using binds = decltype(std::tuple_cat(std::declval<typename as_bind<Os>::type>()...));
    static constexpr auto bound = bound_ports(static_cast<binds*>(nullptr));
};
template <fixed_string Name, class Base>
struct entry<port<Name, Base>> {
    static constexpr auto name = Name;
    using base = Base;
};

template <class List> struct list;
template <template <class...> class L, class... Ts>
struct list<L<Ts...>> {
    static constexpr std::size_t size = sizeof...(Ts);
    using sequence = std::make_index_sequence<size>;
    static constexpr std::array<std::string_view, size> names{entry<Ts>::name.view()...};
    template <std::size_t I>
    using at = entry<detail::at<I, Ts...>>;
};

template <class E> struct export_names;
template <fixed_string... N>
struct export_names<exports<N...>> {
    static constexpr std::array<std::string_view, sizeof...(N)> value{N.view()...};
};

template <class S> struct ports_of { using type = ports<>; };
template <class S> requires requires { typename S::ports; }
struct ports_of<S> { using type = typename S::ports; };
template <class S> struct subgroups_of { using type = subgroups<>; };
template <class S> requires requires { typename S::subgroups; }
struct subgroups_of<S> { using type = typename S::subgroups; };
template <class S> struct params_of { using type = no_params; };
template <class S> requires requires { typename S::params; }
struct params_of<S> { using type = typename S::params; };
template <class S> struct implements_of { using type = implements<>; };
template <class S> requires requires { typename S::implements; }
struct implements_of<S> { using type = typename S::implements; };

/// Everything the library reads from a specification.
template <class Spec>
struct model {
    using insts = list<typename Spec::instances>;
    using prts = list<typename ports_of<Spec>::type>;
    using subs = list<typename subgroups_of<Spec>::type>;
    using params = typename params_of<Spec>::type;
    using contracts = typename implements_of<Spec>::type;

    static constexpr bool has_ports = prts::size != 0;
    static constexpr std::size_t inst(std::string_view n) { return find(insts::names, n); }
    static constexpr std::size_t prt(std::string_view n) { return find(prts::names, n); }
    static constexpr std::size_t sub(std::string_view n) { return find(subs::names, n); }

    // The same as variables: the compiler evaluates each name once per group.
    template <fixed_string N> static constexpr std::size_t inst_v = inst(N.view());
    template <fixed_string N> static constexpr std::size_t prt_v = prt(N.view());
    template <fixed_string N> static constexpr std::size_t sub_v = sub(N.view());

    // Without an `exports` list everything is visible from outside.
    static constexpr bool is_exported(std::string_view n) {
        if constexpr (requires { typename Spec::exports; })
            return find(export_names<typename Spec::exports>::value, n) != npos;
        else
            return true;
    }
};

/// Is `Target` reachable from outside the group `Spec`?
template <class Spec, fixed_string Target>
consteval bool visible_outside() {
    using M = model<Spec>;
    if constexpr (dotted<Target>) {
        constexpr std::size_t s = M::template sub_v<head_of<Target>()>;
        if constexpr (s == npos) return false;
        else return M::is_exported(head_of<Target>().view()) &&
                    visible_outside<typename M::subs::template at<s>::spec, tail_of<Target>()>();
    } else {
        return (M::template inst_v<Target> != npos || M::template sub_v<Target> != npos) &&
               M::is_exported(Target.view());
    }
}

/// May an instance of `Spec` name `Target` in its `sees`?
template <class Spec, fixed_string Target>
consteval bool visible_inside() {
    using M = model<Spec>;
    if constexpr (dotted<Target>) {
        constexpr std::size_t s = M::template sub_v<head_of<Target>()>;
        if constexpr (s == npos) return false;
        else return visible_outside<typename M::subs::template at<s>::spec, tail_of<Target>()>();
    } else {
        return M::template inst_v<Target> != npos || M::template prt_v<Target> != npos;
    }
}

template <auto A, class P>
constexpr decltype(auto) argument(const P& params) {
    using T = std::remove_cv_t<decltype(A)>;
    if constexpr (std::is_member_object_pointer_v<T>) {
        static_assert(requires { params.*A; },
                      "classgroup: construct<> names a member that is not in this group's params");
        return (params.*A);
    } else {
        return A;
    }
}
template <fixed_string S>
constexpr const char* unwrap(name_t<S>) {
    return S.data;
}
template <class T>
constexpr T&& unwrap(T&& v) {
    return static_cast<T&&>(v);
}

// --- coordination mixins ---

// A mixin adds behaviour, not state.  A stateless mixin with trivial special
// members also cannot run code while the group is under construction.  A mixin that
// implements an interface may carry that interface's vtable pointer; the library
// cannot check its constructor and destructor, which must not call see().
template <class M>
inline constexpr bool stateless_mixin =
    (std::is_empty_v<M> && std::is_trivially_default_constructible_v<M> &&
     std::is_trivially_destructible_v<M>) ||
    (std::is_polymorphic_v<M> && sizeof(M) == sizeof(void*));

template <class M>
concept has_on_wired = requires(M& m) { m.on_wired(); };

#if defined(_MSC_VER)
#define CG_EMPTY_BASES __declspec(empty_bases)
#else
#define CG_EMPTY_BASES
#endif

template <class Node, class Base, class Methods>
struct node_base;
template <class Node, class Base, template <class> class... Mixins>
struct CG_EMPTY_BASES node_base<Node, Base, methods<Mixins...>> : Base, Mixins<Node>... {
    static_assert(!std::is_final_v<Base>, "classgroup: an instance class must not be final");
    static_assert((... && stateless_mixin<Mixins<Node>>),
                  "classgroup: a coordination mixin must not have data members, a user-provided "
                  "default constructor or a destructor");
    static constexpr int wired_hooks = (0 + ... + int(has_on_wired<Mixins<Node>>));
    static_assert(wired_hooks <= 1, "classgroup: two mixins of one instance define on_wired()");

    template <class P, auto... A>
    node_base(const P& params, construct<A...>)
        : Base(unwrap(argument<A>(params))...) {}
};

template <std::size_t I, class Node, class Methods>
struct mixin_at { using type = void; };
template <std::size_t I, class Node, template <class> class... M>
    requires(I < sizeof...(M))
struct mixin_at<I, Node, methods<M...>> { using type = at<I, M<Node>...>; };

template <class Methods> inline constexpr std::size_t mixin_count = 0;
template <template <class> class... M>
inline constexpr std::size_t mixin_count<methods<M...>> = sizeof...(M);

struct no_link {};
struct embed_t {};
template <class Spec, std::size_t I>
struct node_leaf;

}  // namespace detail

// ----------------------------------------------------------------- node ------

/// The class synthesized for one instance: the base class plus its coordination
/// methods.  An instance with at least one edge holds one pointer to its group.
template <class Spec, fixed_string Name>
class node : public detail::node_base<
                 node<Spec, Name>,
                 typename detail::model<Spec>::insts::template at<
                     detail::model<Spec>::template inst_v<Name>>::base,
                 typename detail::model<Spec>::insts::template at<
                     detail::model<Spec>::template inst_v<Name>>::methods_t> {
    using model = detail::model<Spec>;
    using entry = typename model::insts::template at<model::template inst_v<Name>>;
    using methods_t = typename entry::methods_t;
    static constexpr bool linked = !entry::edges.empty();

public:
    using base_type = typename entry::base;

    node(const node&) = delete;
    node& operator=(const node&) = delete;

private:
    // Only a group creates nodes.
    template <class, std::size_t> friend struct detail::node_leaf;
    node(group<Spec>* owner, const typename model::params& params)
        : node::node_base(params, typename entry::construct_t{}) {
        if constexpr (linked) owner_ = owner;
    }

    // Only the coordination methods of this very instance may follow its edges.
    static_assert(detail::mixin_count<methods_t> <= 8, "classgroup: at most 8 mixins per instance");
    friend typename detail::mixin_at<0, node, methods_t>::type;
    friend typename detail::mixin_at<1, node, methods_t>::type;
    friend typename detail::mixin_at<2, node, methods_t>::type;
    friend typename detail::mixin_at<3, node, methods_t>::type;
    friend typename detail::mixin_at<4, node, methods_t>::type;
    friend typename detail::mixin_at<5, node, methods_t>::type;
    friend typename detail::mixin_at<6, node, methods_t>::type;
    friend typename detail::mixin_at<7, node, methods_t>::type;

    /// The sibling behind the edge `Target`.
    template <fixed_string Target>
    [[nodiscard]] auto& see(name_t<Target>) noexcept {
        return follow<Target>(owner_);
    }
    template <fixed_string Target>
    [[nodiscard]] const auto& see(name_t<Target>) const noexcept {
        return follow<Target>(owner_);
    }

    template <fixed_string Target, class Link>
    static auto& follow(const Link& owner) noexcept {
        constexpr bool declared = detail::find(entry::edges, Target.view()) != detail::npos;
        static_assert(declared, "classgroup: this instance does not declare a `sees` edge to Target");
        if constexpr (declared) {
            using iface = typename entry::template interface<Target>;
            auto& target = owner->template inside<Target>();
            if constexpr (std::is_void_v<iface>) return target;
            else return static_cast<iface&>(target);
        } else {
            return owner;
        }
    }

    using link = std::conditional_t<linked, group<Spec>*, detail::no_link>;
#if defined(_MSC_VER)
    [[msvc::no_unique_address]] link owner_{};
#else
    [[no_unique_address]] link owner_{};
#endif
};

/// Inside a mixin: the full instance, from the mixin's `this`.
template <template <class> class Mixin, class Self>
constexpr Self& self(Mixin<Self>* mixin) noexcept {
    return static_cast<Self&>(*mixin);
}
template <template <class> class Mixin, class Self>
constexpr const Self& self(const Mixin<Self>* mixin) noexcept {
    return static_cast<const Self&>(*mixin);
}

// ---------------------------------------------------------- static checks ----

namespace detail {

template <class Spec, fixed_string Instance, fixed_string Target>
struct check_edge {
    static_assert(Target.view() != Instance.view(), "classgroup: an instance cannot see itself");
    static_assert(visible_inside<Spec, Target>(),
                  "classgroup: `sees` target is no instance or port of this group and no exported "
                  "instance of a subgroup");
};

/// The class behind a visible target.
template <class Spec, fixed_string Target>
consteval auto target_class() {
    using M = model<Spec>;
    if constexpr (!visible_inside<Spec, Target>()) {
        return std::type_identity<void>{};
    } else if constexpr (dotted<Target>) {
        using sub = typename M::subs::template at<M::template sub_v<head_of<Target>()>>;
        return target_class<typename sub::spec, tail_of<Target>()>();
    } else if constexpr (M::template inst_v<Target> != npos) {
        return std::type_identity<node<Spec, Target>>{};
    } else {
        return std::type_identity<typename M::prts::template at<M::template prt_v<Target>>::base>{};
    }
}

template <class Spec, fixed_string Instance, fixed_string Target, class Iface>
struct check_interface : check_edge<Spec, Instance, Target> {
    using target = typename decltype(target_class<Spec, Target>())::type;
    static_assert(std::is_void_v<target> || std::derived_from<target, Iface>,
                  "classgroup: a `sees_as` target does not implement the interface");
};

template <class Spec, fixed_string Instance, class Option>
struct check_option : std::true_type {};
template <class Spec, fixed_string Instance, fixed_string... T>
struct check_option<Spec, Instance, sees<T...>>
    : std::bool_constant<(... && (sizeof(check_edge<Spec, Instance, T>) > 0))> {};
template <class Spec, fixed_string Instance, fixed_string T, class I>
struct check_option<Spec, Instance, sees_as<T, I>>
    : std::bool_constant<(sizeof(check_interface<Spec, Instance, T, I>) > 0)> {};

template <class Spec, class Instance>
struct check_instance;
template <class Spec, fixed_string Name, class Base, class... Os>
struct check_instance<Spec, instance<Name, Base, Os...>> {
    static_assert(unique(entry<instance<Name, Base, Os...>>::edges),
                  "classgroup: duplicate `sees` target");
    static constexpr bool ok = (... && check_option<Spec, Name, Os>::value);
};

template <class Spec, class Instances>
struct check_instances;
template <class Spec, class... Is>
struct check_instances<Spec, instances<Is...>> {
    static constexpr bool ok = (... && check_instance<Spec, Is>::ok);
};

template <class Spec, class Exports>
struct check_exports;
template <class Spec, fixed_string Name>
struct check_export {
    static_assert(model<Spec>::template inst_v<Name> != npos || model<Spec>::template sub_v<Name> != npos,
                  "classgroup: exports names no instance or subgroup of this group");
};
template <class Spec, fixed_string... N>
struct check_exports<Spec, exports<N...>> {
    static constexpr bool ok = (... && (sizeof(check_export<Spec, N>) > 0));
};

// One bind<Port, Source> of a subgroup.
template <class Parent, class Child, class Bind>
struct check_bind {
    static constexpr std::size_t p = model<Child>::template prt_v<Bind::port>;
    static constexpr std::size_t s = model<Parent>::template inst_v<Bind::source>;
    static_assert(p != npos, "classgroup: bind names no port of the subgroup");
    static_assert(s != npos, "classgroup: bind names no instance of the parent group");
    static consteval bool typed() {
        if constexpr (p != npos && s != npos)
            return std::derived_from<typename model<Parent>::insts::template at<s>::base,
                                     typename model<Child>::prts::template at<p>::base>;
        else
            return true;
    }
    static_assert(typed(), "classgroup: the bound instance does not have the port's class");
};
template <class Parent, class Sub, class Binds = typename Sub::binds>
struct check_subgroup;
template <class Parent, class Sub, class... Bs>
struct check_subgroup<Parent, Sub, std::tuple<Bs...>> {
    static constexpr bool ok = (... && (sizeof(check_bind<Parent, typename Sub::spec, Bs>) > 0));
    static_assert(unique(Sub::bound), "classgroup: a port is bound twice");
    static consteval bool complete() {
        for (auto n : model<typename Sub::spec>::prts::names)
            if (find(Sub::bound, n) == npos) return false;
        return true;
    }
    static_assert(complete(), "classgroup: a port of the subgroup is not bound");
};
template <class Spec, std::size_t... I>
consteval bool check_subgroups(std::index_sequence<I...>) {
    return (... && check_subgroup<Spec, typename model<Spec>::subs::template at<I>>::ok);
}

constexpr bool plain_name(std::string_view n) {
    return !n.empty() && find_dot(n) == npos;
}
template <std::size_t N>
constexpr bool plain_names(const std::array<std::string_view, N>& names) {
    for (auto n : names)
        if (!plain_name(n)) return false;
    return true;
}

template <class Spec, fixed_string Name, class Iface>
consteval bool exports_as() {
    using M = model<Spec>;
    if constexpr (M::template inst_v<Name> == npos) return false;
    else return M::is_exported(Name.view()) && std::derived_from<node<Spec, Name>, Iface>;
}

template <class Spec, class Contract>
inline constexpr bool satisfied = false;
template <class Spec, fixed_string... N, class... I>
inline constexpr bool satisfied<Spec, contract<exported<N, I>...>> =
    (... && exports_as<Spec, N, I>());

template <class Spec, class Contract>
struct check_contract {
    static_assert(satisfied<Spec, Contract>,
                  "classgroup: the group does not satisfy a contract it implements: an export is "
                  "missing, not exported, or lacks the interface");
};
template <class Spec, class Contracts>
struct check_contracts;
template <class Spec, class... C>
struct check_contracts<Spec, implements<C...>> {
    static constexpr bool ok = (... && (sizeof(check_contract<Spec, C>) > 0));
};

template <class Spec>
struct validate {
    using M = model<Spec>;
    static constexpr auto names = concat(concat(M::insts::names, M::prts::names), M::subs::names);
    static_assert(plain_names(names),
                  "classgroup: a name must not be empty and must not contain a dot");
    static_assert(unique(names),
                  "classgroup: instance, port and subgroup names must be unique in a group");
    static_assert(check_instances<Spec, typename Spec::instances>::ok);
    static_assert(check_subgroups<Spec>(typename M::subs::sequence{}));
    static_assert([] {
        if constexpr (requires { typename Spec::exports; })
            return check_exports<Spec, typename Spec::exports>::ok;
        else
            return true;
    }());
};

// --- storage ---

template <class Spec, std::size_t I>
struct node_leaf {
    using type = node<Spec, model<Spec>::insts::template at<I>::name>;
    type value;
    node_leaf(group<Spec>* owner, const typename model<Spec>::params& p) : value(owner, p) {}
};
template <class Spec, class Seq>
struct node_store;
template <class Spec, std::size_t... I>
struct node_store<Spec, std::index_sequence<I...>> : node_leaf<Spec, I>... {
    node_store([[maybe_unused]] group<Spec>* owner,
               [[maybe_unused]] const typename model<Spec>::params& p)
        : node_leaf<Spec, I>(owner, p)... {}
};

template <class Spec, std::size_t I>
struct sub_leaf {
    using entry = typename model<Spec>::subs::template at<I>;
    using type = group<typename entry::spec>;
    using child_params = typename model<typename entry::spec>::params;
    type value;
    explicit sub_leaf(const typename model<Spec>::params& p)
        : value(embed_t{}, make(p, typename entry::construct_t{})) {}

private:
    template <auto... A>
    static child_params make([[maybe_unused]] const typename model<Spec>::params& p,
                             construct<A...>) {
        return child_params{unwrap(argument<A>(p))...};
    }
};
template <class Spec, class Seq>
struct sub_store;
template <class Spec, std::size_t... I>
struct sub_store<Spec, std::index_sequence<I...>> : sub_leaf<Spec, I>... {
    explicit sub_store([[maybe_unused]] const typename model<Spec>::params& p)
        : sub_leaf<Spec, I>(p)... {}
};

template <class Spec, std::size_t I>
struct port_leaf {
    typename model<Spec>::prts::template at<I>::base* value = nullptr;
};
template <class Spec, class Seq>
struct port_store;
template <class Spec, std::size_t... I>
struct port_store<Spec, std::index_sequence<I...>> : port_leaf<Spec, I>... {};

}  // namespace detail

// ---------------------------------------------------------------- group ------

/// The container: owns every instance and subgroup of `Spec` by value.
///
/// Phase 0  constructs subgroups, then instances.  A base class has no way to
///          name a sibling, so the order carries no meaning.
/// Phase 1  is empty.  Edges are types, not data.
/// Phase 2  binds the ports of subgroups and runs the on_wired() hooks.
template <class Spec>
class group : private detail::sub_store<Spec, typename detail::model<Spec>::subs::sequence>,
              private detail::node_store<Spec, typename detail::model<Spec>::insts::sequence>,
              private detail::port_store<Spec, typename detail::model<Spec>::prts::sequence> {
    using model = detail::model<Spec>;
    using sub_store = detail::sub_store<Spec, typename model::subs::sequence>;
    using node_store = detail::node_store<Spec, typename model::insts::sequence>;
    static_assert(sizeof(detail::validate<Spec>) > 0);
    static_assert(detail::check_contracts<Spec, typename model::contracts>::ok);

public:
    using spec = Spec;
    using params = typename model::params;

    /// A group with ports exists only as a subgroup: its parent binds the ports.
    explicit group(const params& p = params{})
        requires(!model::has_ports)
        : group(p, 0) {}

    group(const group&) = delete;
    group& operator=(const group&) = delete;

    /// An exported instance ("inst"), subgroup ("sub") or both ("sub.inst").
    template <fixed_string Name>
    [[nodiscard]] auto& operator[](name_t<Name>) noexcept {
        return outside<Name>(*this);
    }
    template <fixed_string Name>
    [[nodiscard]] const auto& operator[](name_t<Name>) const noexcept {
        return outside<Name>(const_cast<group&>(*this));
    }

private:
    template <class, fixed_string> friend class node;
    template <class> friend class group;
    template <class, std::size_t> friend struct detail::sub_leaf;

    // Not embedded, or embedded without ports: complete at once.
    group(const params& p, int) : sub_store(p), node_store(this, p) { finish(); }
    group(detail::embed_t, const params& p) : sub_store(p), node_store(this, p) {
        if constexpr (!model::has_ports) finish();
    }

    template <std::size_t I>
    auto& node_at() noexcept { return static_cast<detail::node_leaf<Spec, I>&>(*this).value; }
    template <std::size_t I>
    auto& sub_at() noexcept { return static_cast<detail::sub_leaf<Spec, I>&>(*this).value; }
    template <std::size_t I>
    auto& port_at() noexcept { return static_cast<detail::port_leaf<Spec, I>&>(*this).value; }

    template <fixed_string Name>
    static auto& outside(group& g) noexcept {
        constexpr bool visible = detail::visible_outside<Spec, Name>();
        static_assert(visible, "classgroup: this name is not exported by the group");
        if constexpr (!visible) return g;
        else return g.template inside<Name>();
    }

    template <fixed_string Name>
    auto& inside() noexcept {
        if constexpr (detail::dotted<Name>) {
            constexpr auto head = detail::head_of<Name>();
            constexpr auto tail = detail::tail_of<Name>();
            return sub_at<model::template sub_v<head>>()[name_t<tail>{}];
        } else if constexpr (model::template inst_v<Name> != detail::npos) {
            return node_at<model::template inst_v<Name>>();
        } else if constexpr (model::template prt_v<Name> != detail::npos) {
            return *port_at<model::template prt_v<Name>>();
        } else {
            return sub_at<model::template sub_v<Name>>();
        }
    }

    void finish() {
        finish_subs(typename model::subs::sequence{});
        run_hooks(typename model::insts::sequence{});
    }
    template <std::size_t... I>
    void finish_subs(std::index_sequence<I...>) {
        (finish_sub<I>(), ...);
    }
    template <std::size_t... I>
    void run_hooks(std::index_sequence<I...>) {
        (hook(node_at<I>()), ...);
    }

    template <std::size_t I>
    void finish_sub() {
        using embedded = typename model::subs::template at<I>;
        using child = detail::model<typename embedded::spec>;
        if constexpr (child::has_ports) {
            auto& sub = sub_at<I>();
            bind_ports<child>(sub, static_cast<typename embedded::binds*>(nullptr));
            sub.finish();
        }
    }

    template <class Child, class Sub, class... B>
    void bind_ports(Sub& sub, std::tuple<B...>*) {
        ((sub.template port_at<Child::template prt_v<B::port>>() =
              &node_at<model::template inst_v<B::source>>()),
         ...);
    }

    template <class Node>
    static void hook(Node& n) {
        if constexpr (Node::wired_hooks != 0) n.on_wired();
    }
};

// ------------------------------------------------------------- contracts -----

/// Static use of a contract: template <cg::satisfies<LayerStore> G> void f(G&);
template <class Group, class Contract>
concept satisfies = detail::satisfied<typename Group::spec, Contract>;

/// Dynamic use of a contract: a borrowed view on any group that satisfies it.
template <class Contract>
class ref;
template <fixed_string... N, class... I>
class ref<contract<exported<N, I>...>> {
    static_assert(sizeof...(N) > 0, "classgroup: a contract exports nothing");
    static constexpr std::array<std::string_view, sizeof...(N)> names{N.view()...};
    static_assert(detail::unique(names), "classgroup: a contract lists an export twice");

public:
    template <class Spec>
        requires satisfies<group<Spec>, contract<exported<N, I>...>>
    ref(group<Spec>& g) noexcept : targets_(static_cast<I*>(&g[name_t<N>{}])...) {}

    template <fixed_string Name>
    [[nodiscard]] auto& operator[](name_t<Name>) const noexcept {
        constexpr std::size_t i = detail::find(names, Name.view());
        static_assert(i != detail::npos, "classgroup: not part of this contract");
        return *std::get<i>(targets_);
    }

private:
    std::tuple<I*...> targets_;
};

/// Owns a group and shows only its contract.
template <class Contract>
class owner : public ref<Contract> {
public:
    template <class Spec>
    explicit owner(std::unique_ptr<group<Spec>> g)
        : ref<Contract>(*g), group_(g.release(), [](void* p) { delete static_cast<group<Spec>*>(p); }) {}

private:
    std::unique_ptr<void, void (*)(void*)> group_;
};

template <class Contract, class Group>
[[nodiscard]] owner<Contract> make(const typename Group::params& p = typename Group::params{}) {
    return owner<Contract>(std::make_unique<Group>(p));
}

// -------------------------------------------------------------- topology -----

namespace detail {

// The analysis works on the whole tree: every instance of the group and of its
// subgroups is a vertex, named "inst" or "sub.inst".  An edge to a port leads to
// the instance the parent bound to it.

template <class Spec>
constexpr std::size_t flat_size();
template <class Spec>
constexpr std::size_t flat_index(std::string_view name);

template <class Spec, std::size_t... I>
constexpr std::size_t flat_size_subs(std::index_sequence<I...>) {
    return (std::size_t{0} + ... + flat_size<typename model<Spec>::subs::template at<I>::spec>());
}
template <class Spec>
constexpr std::size_t flat_size() {
    return model<Spec>::insts::size + flat_size_subs<Spec>(typename model<Spec>::subs::sequence{});
}

template <class Spec, std::size_t... I>
constexpr std::size_t flat_index_sub([[maybe_unused]] std::size_t sub,
                                     [[maybe_unused]] std::string_view tail,
                                     std::index_sequence<I...>) {
    [[maybe_unused]] std::size_t offset = model<Spec>::insts::size;
    std::size_t result = npos;
    ([&] {
        using child = typename model<Spec>::subs::template at<I>::spec;
        if (I == sub)
            if (const std::size_t i = flat_index<child>(tail); i != npos) result = offset + i;
        offset += flat_size<child>();
    }(), ...);
    return result;
}
template <class Spec>
constexpr std::size_t flat_index(std::string_view name) {
    const std::size_t d = find_dot(name);
    if (d == npos) return model<Spec>::inst(name);
    const std::size_t sub = model<Spec>::sub(name.substr(0, d));
    if (sub == npos) return npos;
    return flat_index_sub<Spec>(sub, name.substr(d + 1), typename model<Spec>::subs::sequence{});
}

template <std::size_t N>
using adjacency = std::array<std::array<bool, N>, N>;
template <class Spec>
using port_targets = std::array<std::size_t, model<Spec>::prts::size>;

template <class Spec, std::size_t N>
constexpr void flat_edges(adjacency<N>& m, std::size_t base, const port_targets<Spec>& ports);

template <class Spec, std::size_t N, std::size_t... I>
constexpr void flat_instance_edges([[maybe_unused]] adjacency<N>& m,
                                   [[maybe_unused]] std::size_t base,
                                   [[maybe_unused]] const port_targets<Spec>& ports,
                                   std::index_sequence<I...>) {
    ([&] {
        for (auto target : model<Spec>::insts::template at<I>::edges) {
            std::size_t to = npos;
            if (const std::size_t p = model<Spec>::prt(target); p != npos) to = ports[p];
            else if (const std::size_t i = flat_index<Spec>(target); i != npos) to = base + i;
            if (to != npos) m[base + I][to] = true;
        }
    }(), ...);
}

template <class Parent, class Child, class... B>
constexpr void bound_targets([[maybe_unused]] port_targets<Child>& targets,
                             [[maybe_unused]] std::size_t base, std::tuple<B...>*) {
    ([&] {
        const std::size_t port = model<Child>::prt(B::port.view());
        const std::size_t source = model<Parent>::inst(B::source.view());
        if (port != npos && source != npos) targets[port] = base + source;
    }(), ...);
}

template <class Spec, std::size_t N, std::size_t... I>
constexpr void flat_subgroup_edges([[maybe_unused]] adjacency<N>& m, std::size_t base,
                                   std::index_sequence<I...>) {
    [[maybe_unused]] std::size_t offset = base + model<Spec>::insts::size;
    ([&] {
        using sub = typename model<Spec>::subs::template at<I>;
        port_targets<typename sub::spec> targets{};
        for (auto& t : targets) t = npos;
        bound_targets<Spec, typename sub::spec>(targets, base,
                                                static_cast<typename sub::binds*>(nullptr));
        flat_edges<typename sub::spec, N>(m, offset, targets);
        offset += flat_size<typename sub::spec>();
    }(), ...);
}

template <class Spec, std::size_t N>
constexpr void flat_edges(adjacency<N>& m, std::size_t base, const port_targets<Spec>& ports) {
    flat_instance_edges<Spec, N>(m, base, ports, typename model<Spec>::insts::sequence{});
    flat_subgroup_edges<Spec, N>(m, base, typename model<Spec>::subs::sequence{});
}

template <class Spec>
struct topology {
    static constexpr std::size_t n = flat_size<Spec>();

    static constexpr adjacency<n> direct = [] {
        adjacency<n> m{};
        port_targets<Spec> open{};   // the ports of the outermost group lead nowhere
        for (auto& t : open) t = npos;
        flat_edges<Spec, n>(m, 0, open);
        return m;
    }();

    /// Is there a path of at least one edge?
    static constexpr bool reaches(std::size_t from, std::size_t to) {
        std::array<bool, n> seen{};
        std::array<std::size_t, n> todo{};
        std::size_t count = 0;
        todo[count++] = from;
        while (count != 0) {
            const std::size_t i = todo[--count];
            for (std::size_t j = 0; j < n; ++j)
                if (direct[i][j] && !seen[j]) {
                    seen[j] = true;
                    todo[count++] = j;
                }
        }
        return seen[to];
    }

    static constexpr bool acyclic() {
        std::array<std::size_t, n> incoming{}, todo{};
        std::size_t count = 0, removed = 0;
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t j = 0; j < n; ++j)
                if (direct[i][j]) ++incoming[j];
        for (std::size_t i = 0; i < n; ++i)
            if (incoming[i] == 0) todo[count++] = i;
        while (count != 0) {
            const std::size_t i = todo[--count];
            ++removed;
            for (std::size_t j = 0; j < n; ++j)
                if (direct[i][j] && --incoming[j] == 0) todo[count++] = j;
        }
        return removed == n;
    }
};

template <class Spec, fixed_string Name>
consteval std::size_t known() {
    constexpr std::size_t i = flat_index<Spec>(Name.view());
    static_assert(i != npos, "classgroup: no such instance");
    return i;
}

inline std::string dot_id(const std::string& prefix, std::string_view name) {
    return '"' + prefix + std::string(name) + '"';
}
inline void dot_node(std::string& out, const std::string& indent, const std::string& prefix,
                      std::string_view name, const char* style) {
    out += indent + dot_id(prefix, name) + " [label=\"" + std::string(name) + "\"" + style + "];\n";
}

template <class... B>
void dot_binds(std::string& out, const std::string& prefix, const std::string& indent,
               const std::string& sub, std::tuple<B...>*) {
    ((out += indent + dot_id(prefix + sub + ".", B::port.view()) + " -> " +
             dot_id(prefix, B::source.view()) + " [style=dashed];\n"),
     ...);
}

template <class Spec>
void dot_body(std::string& out, const std::string& prefix, const std::string& indent);

template <class Sub>
void dot_subgroup(std::string& out, const std::string& prefix, const std::string& indent) {
    const std::string name(Sub::name.view());
    out += indent + "subgraph \"cluster_" + prefix + name + "\" {\n";
    out += indent + "  label=\"" + name + "\";\n";
    dot_body<typename Sub::spec>(out, prefix + name + ".", indent + "  ");
    out += indent + "}\n";
    dot_binds(out, prefix, indent, name, static_cast<typename Sub::binds*>(nullptr));
}

template <class Spec, std::size_t... I>
void dot_subgroups(std::string& out, const std::string& prefix, const std::string& indent,
                   std::index_sequence<I...>) {
    (dot_subgroup<typename model<Spec>::subs::template at<I>>(out, prefix, indent), ...);
}

template <class Entry>
void dot_edges(std::string& out, const std::string& prefix, const std::string& indent) {
    for (auto target : Entry::edges)
        out += indent + dot_id(prefix, Entry::name.view()) + " -> " + dot_id(prefix, target) + ";\n";
}

template <class Spec, std::size_t... I>
void dot_instances(std::string& out, const std::string& prefix, const std::string& indent,
                   std::index_sequence<I...>) {
    (dot_edges<typename model<Spec>::insts::template at<I>>(out, prefix, indent), ...);
}

template <class Spec>
void dot_body(std::string& out, const std::string& prefix, const std::string& indent) {
    using M = model<Spec>;
    for (auto n : M::insts::names) dot_node(out, indent, prefix, n, "");
    for (auto n : M::prts::names) dot_node(out, indent, prefix, n, ", style=dashed");
    dot_subgroups<Spec>(out, prefix, indent, typename M::subs::sequence{});
    dot_instances<Spec>(out, prefix, indent, typename M::insts::sequence{});
}

}  // namespace detail

// Architecture rules for a static_assert.  A name is "inst" or "sub.inst".  The
// rules look at the whole tree: they follow port bindings and ignore `exports`.

/// Does A have an edge to B, directly or through a port?
template <class Group, fixed_string A, fixed_string B>
inline constexpr bool sees_v = detail::topology<typename Group::spec>::direct
    [detail::known<typename Group::spec, A>()][detail::known<typename Group::spec, B>()];

/// Is there a path of edges from A to B?
template <class Group, fixed_string A, fixed_string B>
inline constexpr bool reaches_v = detail::topology<typename Group::spec>::reaches(
    detail::known<typename Group::spec, A>(), detail::known<typename Group::spec, B>());

/// Is the group, with its subgroups, free of cycles?
template <class Group>
inline constexpr bool acyclic_v = detail::topology<typename Group::spec>::acyclic();

/// The group's architecture as a Graphviz graph.
template <class Group>
[[nodiscard]] std::string to_dot(std::string_view title = "group") {
    std::string out = "digraph \"" + std::string(title) + "\" {\n";
    detail::dot_body<typename Group::spec>(out, "", "  ");
    return out + "}\n";
}

}  // namespace cg

#endif  // CLASSGROUP_HPP
