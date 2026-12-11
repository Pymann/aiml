# spec/03a — `let`: a type-inferred, single-assignment binding

`let` is a shorthand for `decl` that infers its type from the initializer and binds the
name once. It is exactly:

```
let: [NAME, INIT]            ==  decl: [NAME, <type of INIT>, INIT, { const: true }]
let: [NAME, INIT, { MOD… }]  ==  the same, carrying the modifiers (e.g. lifetime)
```

There is no new runtime semantics: a `let` lowers to a `const` `DeclStmt` whose type the
compiler fills from the initializer, after which every existing ownership, drop and
borrow pass runs unchanged. Ownership is the same as for `decl` (spec/61): a `ptr<T>` from
`{ new: T }` is scope-owned and dropped at scope end on every path, so no `free:` is needed.

## §1 Properties

1. **Type inferred** from the initializer (§3). Function signatures, model fields and class
   members stay explicitly typed, so every inference has an explicit anchor.
2. **Single assignment** — the binding is `const`: `set:`/`idx:` that would rebind the whole
   value is a compile error (`Cannot assign to const variable`). This is *binding*
   immutability, not object immutability: methods and field writes on the bound object are
   allowed (`c.bump`, `set: [c.n, …]`).
3. **Ownership as for `decl`** — `ptr<T>` → scope drop, string/container → refcounted handle,
   value → stack. A move out of a `let` (return, pass to a `ptr<T>` parameter) is allowed.

## §2 Why binding-, not object-immutability

A deep (object) `let` cannot be enforced for containers: a `list<T>`/`map<…>` is a shared
handle (spec/61 §5), so a second handle can mutate it regardless. Promising object
immutability would be a guarantee the language cannot keep. Real read-only containers would
need a type modifier (`readonly<list<T>>`) that travels through assignment and parameters —
a separate feature, not `let`.

## §3 Inference rules

| initializer | inferred type |
|---|---|
| `{ new: T }` | `ptr<T>` (scope) |
| call / method (`fn`, `recv.method`, `<.method`) | the declared return type |
| `{ copy: a }` / `{ clone: a }` | the type of `a` |
| integer literal | `i32`; float → `f64`; `true`/`false` → `bool`; `"…"` / `"…${x}…"` → `string` |
| `null`, `[]`, `{}` | error — no decidable type; use `decl` |
| non-empty list literal | error — `list<i32>` vs `list<i64>` is not guessed; use `decl` |
| `at`, operators | left to `decl` in this version |

An undecidable initializer is a compile error that names the binding and points at `decl`.

## §4 Aliasing

`let` removes *rebind* aliasing (the name points at one object for its whole life). It does
**not** remove *container* aliasing: `let: [b, a]` with `a: list<T>` would make `b` the same
handle as `a` (a write through either is seen by both). A `let` with a **bare named
container** (variable or field) as its initializer is therefore a compile error:

```
- let: [b, a]            # error: 'let b' would alias the container 'a'
- let: [b, { copy: a }]  # ok: an independent list
- let: [names, { call: [collect] }]   # ok: a fresh result, no alias
```

`decl` keeps the deliberate aliasing for the places that want it. Strings are exempt
(immutable; sharing is unobservable).

## §5 Where `let` does not fit (stays `decl`)

Counters, accumulators and flags that change; empty containers filled later
(`decl: [found, list<string>]`); and anything whose type cannot be inferred (§3).
