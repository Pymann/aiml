# 78 — Union Types (tagged sum types)  [DRAFT]

Status: **Implemented** (Slice 1 = declaration + registry + codegen + drop; Slice 2 = cascade
dispatch 2b/2c + the 1a cast-guard; Slice 3 = `sys.serialize`/`sys.deserialize` round-trip, the
model-field free descriptor, and binary encode/decode + `{clone}` of a union field; the generator
`oneOf`/`anyOf` → union mapping, spec/77). A known gap: **re-binding** a union *model field*
(`set m.u = { new … }`) does not yet drop the old box (the set path), so it leaks the replaced
variant — a scope-drop / clone / (de)serialize all release it correctly.
This is the data-polymorphism
counterpart to interfaces (spec/19/36, behavioral): a union is a closed set of **data** types,
no methods. It is the target of the schema generator's `oneOf`/`anyOf` mapping (spec/77) and is
useful on its own (result types, AST nodes, events).

## 1. What a union is

A value that is **exactly one** of a fixed, named set of types, with a numeric tag saying which.
Because the alternatives have different sizes, a union value cannot be stored inline — it is
**always a pointer to a heap box**:

```
box = { tag : <type_enum value, i32>, payload : <the active variant> }
```

A union-typed field or variable is a pointer to that box, carrying the usual ownership flavor
(spec/61): `ptr<U>` (unique owner — the **default**), `shared<U>` (refcounted), `ref<U>`
(borrowed, non-owning). The union invents no ownership of its own; it reuses the whole pointer
model. The only union-specific machinery is a **tag dispatch** at exactly three points: free
(at unique drop / rc→0), deep copy, and serialization. Inner release of the active variant's
own heap follows the existing composition rule (spec/61 §7) — a variant that is itself a model
with owned fields releases them recursively, once.

## 2. The discriminator is a numeric enum — `type_enum`

- **F78-1** Every union has a numeric discriminator enum, named by `type_enum`, with exactly one
  member per type in `types`. The tag stored in the box is a value of this enum.
- **F78-2** Declaring a union **without** its `type_enum` is a **static error**. The schema
  generator (spec/77) creates the enum alongside the union.
- **F78-3** All type dispatch is numeric (`i32` enum): `type_of`, `is`, the cascade dispatch, the
  coverage check. **No string comparison of types** anywhere in the compiler or runtime dispatch.
  The *only* string→enum mapping is at the deserialization boundary (§6), done once via a lookup
  table — never a per-access string compare.

```yaml
- enum:  { name: ShapeKind, values: [ {Circle: 1}, {Square: 2} ] }
- union: { name: Shape, type_enum: ShapeKind, types: [Circle, Square] }
```

## 3. Construction

A union is built by assigning a **member type** directly into a union-typed slot; the compiler
knows the static type being assigned and **sets the tag automatically** to the matching
`type_enum` member — the programmer never touches the number.

```yaml
- decl: [shp, ptr<Shape>, { new: Circle, rad: 2.0 }]   # box: tag = ShapeKind.Circle, payload = Circle
- set:  [shp, { new: Square, side: 3.0 }]              # rebind: drop the old box, new tag = Square
```

- **F78-4** Assigning a type that is **not** in the union's `types` is a **compile error**
  (static — the assigned type is known).
- **F78-5** `let` (spec/03a) cannot *construct* a union from a concrete variant: inference yields
  the concrete type (`{new: Circle}` → `ptr<Circle>`), not the union, and there is no target type
  to widen to. `let` *can* bind an initializer that is **already** union-typed (e.g. the result of
  a function returning `ptr<Shape>`). A union meant to be rebound needs a mutable `decl` (`let` is
  single-assignment).

## 4. Access — no access without a check

A union never exposes its variant members directly: `shp.rad` on a `ptr<Shape>` is **always** a
static error, regardless of the active variant. Variant data is reachable only through a checked
path.

**Query (runtime, numeric):**
- `shp.type_of` → the active `type_enum` value.
- `shp.is(Circle)` → `bool`.

**Primary access — a cascade function (spec/57), no `match` keyword.** A union *is* a cascade
whose nodes are model types and whose discriminator is `type_enum`; access reuses the cascade
visitor, its numeric dispatch, its coverage check, and — crucially — its **recursive** dispatch,
so deeply nested / recursive unions get a generated recursive walk with no hand-written recursion:

```yaml
- class:
    name: AreaVisitor
    renders: Shape                 # the union is the cascade schema
    rules:
      - { on: Circle, def: { name: circ, args: [[cir, ref<Circle>]], body: [ ... cir.rad ... ] } }
      - { on: Square, def: { name: sq,   args: [[sqr, ref<Square>]], body: [ ... sqr.side ... ] } }
```

Each handler receives the **narrowed** `ref<Variant>`; "access without a check" is structurally
impossible, and coverage (every type handled) is checked statically.

**Invocation — two forms, both supported (resolves Gap 2 = 2b + 2c).** A union cascade can be
driven either way; the compiler accepts both and they share one generated numeric dispatch:

- **2b — free dispatch call (lightweight).** `{ dispatch: [AreaVisitor, shp] }` applies the
  visitor to the union value and **returns the visitor's result** directly. No carrier is
  threaded; this is the common "fold a union to a value" case (area of a shape, size of a node).
  The call site's static type is the visitor's declared return type.
- **2c — carrier form (spec/57, stateful).** The full function-cascade form with carrier/taker
  endpoints: the visitor threads a carrier value through the handlers exactly as spec/57 §M
  describes, so a walk can accumulate or rewrite state. Used when the dispatch is one stage of a
  larger cascade pipeline, or when handlers must pass context down a recursive union.

Both forms use the same `renders:`/`rules:` declaration above; 2b is the degenerate carrier-less
case of 2c (empty carrier), so there is a single coverage check and a single recursive dispatch
for both — no second dispatch representation.

**Lightweight local access** — for a one-off branch without declaring a visitor class, the
existing `cast` (spec/13) narrows the union to a variant; there is no union-specific `get`:
```yaml
- if:
    condition: { call: [shp.is, Circle] }
    then:
      - decl: [cir, ref<Circle>, { cast: [shp, Circle] }]   # ref<Circle>, valid here
      - ... cir.rad ...
```
- **F78-6a** A `cast` of a union to one of its variants is **statically allowed only directly
  inside the then-branch of the matching `if { call: [x.is, T] }`** (rule 1a — a local,
  flow-insensitive, sound rule; no narrowing analysis). A `cast` outside such a guard is a static
  error, and the diagnostic **points the programmer at the cascade function** as the proper tool.
- **F78-6b** There is no `match` keyword and no `get`. Structured/recursive access is a cascade
  function; lightweight access is `type_of`/`is` + a guarded `cast`. A bare member access through
  a union (`x.field`) is a static error.

## 5. Nesting is recursion, not nested dispatch

A union whose variants are themselves unions is a tree of discriminated types. It needs no special
handling: the data model composes (a union-typed field is just another `ptr<U>` → box → box, and
ownership/serialization recurse via §7 composition), and access is **recursion**, not syntactically
nested dispatch — a cascade function dispatches one level and recurses into the sub-union's
dispatch (spec/57 M5). A recursive union (e.g. a JSON value: `JArr`/`JObj` contain the union
again) is walked by one recursive cascade function.

## 6. Serialization

- **F78-7** `sys.serialize` (spec/29) writes the active variant with its readable `__type` string
  (`"__type": "Circle"`). `sys.deserialize` maps that string to the `type_enum` value **once**, via
  a string→tag lookup at the parse boundary (a `strcmp` chain over the variants, one pass per
  value — never a per-access compare), then sets tag + payload; all later dispatch is numeric. The
  serialized form stays human-readable; the runtime stays string-free. A union-typed value or model
  field whose box is null serialises as absent (an omitted field) and round-trips back to null.
- **F78-7a** The variant payload is a **plain-allocated** model (both construction and
  deserialisation `calloc` it, with no refcount header), so it is released like a unique `ptr<T>`
  box, not refcount-decref'd. A union held in a **model field** (`ptr<Union>`) is freed through the
  model's serNodes descriptor via a dedicated `AIML_TD_UNION` node — it tag-dispatches the deep-free
  of the active variant (its own heap, recursively per §7) then releases payload + box — so a model
  with a union field (e.g. every generated `oneOf`/`anyOf` model, spec/77) is leak-free at drop.
- **F78-7b** The same `AIML_TD_UNION` descriptor drives the binary paths too: `enc`/`dec` (used by
  the typed-channel/RPC wire and aiondb persistence) write a `0` marker for a null box, else a `1`
  marker + the `i32` tag + the active variant's encoded payload, and decode rebuilds the box; and
  `{clone}` (memV3 `aiml_clone_deep`) deep-copies the box, the variant model and its heap. All are
  leak-free at drop. (A union variant must be a model, so the payload is plain-allocated and these
  walkers allocate/release it the same way construction does.)

## 7. Scalar variants — forbidden for now

- **F78-8** A union whose `types` include **scalars** (`oneOf: [string, integer, …]`) is a static
  error for now, and the generator aborts on such schemas with a clear message. Long-term, because
  a union value is already a pointer to a box, a scalar can be boxed like a model node and treated
  almost identically — at which point the restriction lifts. Until then only model/`$ref` variants
  are supported.

## 8. Relationship to cascades (spec/57)

A union shares the function-cascade **strategy** — numeric-enum dispatch (the union tag plays the
cascade's `opcode` role), exhaustiveness over the alternatives, and a recursive per-node walk — but
it does **not** route through the spec/57 `cascade_class` machinery itself. That machinery is built
for a different data model and a different job:

- **Data model.** A cascade handler reads a positional bytecode block (`[node_id, field0, …]` as
  `list<i32>`) via `block[idx]`. A union variant is a **typed model behind a pointer** (the box
  payload is `ptr<Model>`); its handler takes a named-field `ref<Variant>`. The discriminant also
  lives elsewhere — `list[0]` for a cascade, the heap-box **tag** for a union.
- **Pattern vs. case.** `cascade_class` is a term-rewriting system: member-class **pools**, `Mask`
  rules (`before`/`on`/`after`, wildcards, specificity) matching **sequences** of nodes in context.
  A union visitor is flat and context-free — one rule per type, no sequences, no specificity.
- **Carrier vs. value.** spec/57 §3a handlers are carrier-only (return `void`, mutate `ref<Carrier>`,
  carrier == taker). The union's **2b** form is the opposite — value-returning handlers, no carrier —
  and has no spec/57 equivalent; the **2c** form (§4) mirrors spec/57's carrier threading.

So the union is implemented as a **dedicated dispatch** that reuses the *approach* (numeric tag
switch + a coverage check + recursion) with its own data binding (a `ref<Variant>` loaded from the
box payload) and both invocation forms. Keeping the tag a numeric enum (§2) is what lets it share
the dispatch strategy without a second dispatch representation. (A future refactor could unify the
two behind one lowering; today they are separate, aligned paths.)

## 9. Generator mapping (spec/77)

Once unions exist, the schema generator maps `oneOf`/`anyOf` of model/`$ref` variants to a `union`
plus its generated `type_enum` (one member per alternative), each alternative emitted as its own
model (spec/77 §4). `oneOf` (exactly one) and `anyOf` (at least one) both map to the union; the
validation nuance (ambiguity for `oneOf`) is deferred. Scalar `oneOf`/`anyOf` still abort (§7).

## Terminology

`types` (the member list in the declaration), `type` (a handler's `on:` / a case), `type_enum`
(the numeric discriminator enum), `type_of` (the active-type query, returns a `type_enum` value).
