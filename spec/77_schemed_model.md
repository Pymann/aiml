# 77 — Schema → Model Generator (`schemed_model`)

## 1. Goal

A build may declare JSON schemas in its project config; the compiler's bundled generator turns
each into an aiml `- model:` definition **before** compilation, and the program imports the
generated file(s) by their known path. No external tool, no code generation step the user runs
by hand: declaring `schemed_model` is enough.

It builds on the read-side `json` value (spec/76). Runtime (de)serialisation of the generated
models uses the existing `sys.serialize` / `sys.deserialize` (spec/29 §5) — the generator does
not emit `from_json`/`to_json`. Paths are handled as `path`, never as string-paths.

## 2. Configuration

```json
{
  "$schema": "exodus.project.config-1.0",
  "name": "app",
  "sources": ["main.aiml"],
  "schemed_model": [
    "schemas/user.schema.json",
    { "file": "schemas/order.json", "out": "generated/order.aiml", "type": "Order" }
  ]
}
```

- **F77-1** Each `schemed_model` entry is either a schema path (string) or an object with
  `file` and optional `out` (output path) / `type` (model name) overrides. The list must be
  non-empty; otherwise the config is refused.
- **F77-2** The optional top-level key `schemed_model_out_dir` sets the output directory
  (default `generated/`). Output paths are build-root-relative, so the program imports a
  generated model as `- import: "generated/<stem>.aiml"`.
- **F77-8** *(2026-12-14)* **Schemas inside a larger document.**  An entry may name root types
  with `pointer`: one local JSON pointer (`"#/components/schemas/CreateTilesetResponse"`) or a
  list of them.  Each pointer becomes a root type (named after its last segment, or `type` when
  there is exactly one pointer); local `$ref`s resolve against the whole document, so an
  official OpenAPI file can be used as it is and only the named types and what they reference
  are generated.  `stem` overrides the output stem (default: the file stem), so the program
  imports `<out_dir>/<stem>.aiml`.
- **F77-9** *(2026-12-14)* `"union": "merge"` on an entry makes every `oneOf`/`anyOf` of that
  schema one flat model instead of a type union (§4.2).  The default is `"union": "union"`.

```json
"schemed_model": [
  { "file": "schemas/pixellab_openapi.json", "stem": "pixellab",
    "pointer": ["#/components/schemas/CreateTilesetBackgroundResponse",
                "#/components/schemas/CreateTilesetResponse"] },
  { "file": "schemas/anthropic_beta_message.schema.json", "stem": "anthropic", "union": "merge" }
]
```

## 3. Build integration

- **F77-3** When a config declares `schemed_model`, the bundled generator runs as an **implicit
  `pre_compilation`** step, **before** any user `pre_compilation` hook — so that hook and the
  compile see the generated files. It is wired automatically; the user does not set
  `pre_compilation`.
- **F77-4** The generator is located as: `$AIML_SCHEMAGEN` if set, else `lib/hooks/schemagen.aiml`
  relative to the running compiler (installed `bin/aiml → ../lib`, or the build tree), else
  `lib/aiml-builtin/hooks/schemagen.aiml` (the release tarball and a venv ship `lib/hooks/` there,
  spec/68 F68-139). It runs
  with the standard hook environment; `AIML_BUILD_CONFIG` lets it read the schema list from the
  config itself, and `AIML_SCHEMED_OUT_DIR` carries the output directory. A non-zero exit ends
  the build, naming the stage (as for any hook, spec/68 F68-87). The generator does not change
  the configuration — it only writes files the import graph then picks up.
- **F77-5** `aiml build gen-hooks [-c <config>]...` runs the generator standalone (regenerate
  models without a full build) and exits.

## 4. Mapping (target: full JSON Schema)

| JSON Schema | aiml |
|---|---|
| `type: object` + `properties` | a `- model:` with one field per property |
| `type: string` | `string` |
| `type: integer` | `i64` |
| `type: number` | `f64` |
| `type: boolean` | `bool` |
| `type: array`, `items` scalar or `$ref`/object | `list<T>` (element type emitted when a type) |
| nested `type: object` | its own type + file; the field is that type (by value) |
| `$ref` / `$defs` (local `#/...`) | the referenced definition becomes its own type + file; the field is that type |
| `allOf` | each part's properties (a part may be a `$ref`) merged into the one model |
| `additionalProperties: T` next to `properties` | a field `additional` of `map<string:T>` |
| `type: object` with only `additionalProperties: T` | the field is `map<string:T>` itself (reads `{"width": 32}` as it is) |
| `type: object` with no shape (`additionalProperties: true`), or no `type` at all | not modelled: a comment line instead of a field; `sys.deserialize` skips the key |
| `oneOf`/`anyOf` with a `{type: null}` alternative, `type: [T, "null"]` | the null alternative only makes the value optional and is dropped; one alternative left → that type |
| `oneOf`/`anyOf` whose alternatives are all the same scalar (`string` \| string enum) | that scalar |
| `enum` | its base scalar type (string enum → `string`, integer enum → `i64`), value-preserving |
| `oneOf` / `anyOf` | a type union (spec/78): each alternative → a variant type (its own file), plus a discriminator enum and a `- union:` in `<Union>.aiml`; the field is `ptr<Union>`. Alternatives must be objects or object `$ref`s — a scalar alternative is rejected (a union member must be a model, spec/78 F78-8) |

### 4.1 Foreign keys

- **F77-10** *(2026-12-14)* A property key that is not an aiml identifier of at least three
  characters (`id`, `NW`, `extra-key`, `2x`) becomes a field of its own name — separators
  (`-`, `.`, space, …) turn into `_`, a leading digit gets `num_`, and a name still shorter than
  three characters is lower-cased with `_key` appended (`id` → `id_key`, `NW` → `nw_key`) — and
  the field carries the original key as its `alias` (spec/15), so `sys.deserialize` reads the
  foreign JSON by the original key.  For now this holds for scalar and list fields: a
  model-typed field under such a key has no default that works (`null` is refused, any other
  value is stored over the struct and crashes `sys.serialize`), and a map field's alias is
  ignored by `sys.serialize`/`sys.deserialize` — both are written as a comment, not a field,
  until the compiler supports them.

### 4.2 `"union": "merge"`

- **F77-11** *(2026-12-14)* With `"union": "merge"` a `oneOf`/`anyOf` whose (non-null)
  alternatives are all objects becomes **one** model holding the properties of every alternative,
  in order of first appearance: a discriminated struct whose discriminator (`type`, `kind`, …) is
  an ordinary field.  It reads foreign JSON whatever the discriminator key is called — the type
  union of §4 serialises with `__type` (spec/78 F78-7) and cannot read an API's own
  discriminator.  A key two alternatives declare with different aiml types is left out with a
  comment (`# content: differs between the merged alternatives`); alternatives of different
  kinds (an object or a list) are not modelled.  Inline objects are named per alternative, so two
  alternatives' different inline shapes under one key clash instead of sharing a type.
- **F77-12** *(2026-12-14)* In the default union mode, an array whose items are a `oneOf`/`anyOf`
  of objects aborts with a message pointing at `"union": "merge"`: `sys.deserialize` does not
  rebuild union boxes inside a list yet.

- **F77-6** A model name comes from the entry's `type`, else the schema's `title`
  (PascalCased), else the file stem. A nested inline object's type name is the parent name +
  PascalCased key; a `$ref` definition keeps its own name's case. Type names must satisfy the
  three-character identifier rule (spec/49 §23); a shorter property key gets an alias (F77-10).
- **F77-7** **One file per type.** Every type (root, nested, `$ref` definition) is written to
  `<out_dir>/<stem>/<Type>.aiml`, importing its referenced sibling types; a barrel
  `<out_dir>/<stem>.aiml` imports them all. The program always imports the barrel at
  `<out_dir>/<stem>.aiml`. A per-entry `out` override is ignored in this split layout (noted at
  generation); overriding the whole split location is future work.

## 5. Status (this version)

Implemented: the full mapping of §4 — objects, scalars, arrays, nested objects, local
`$ref`/`$defs`, `allOf` merge, `additionalProperties`, `enum`→base, and `oneOf`/`anyOf` → a type
union (spec/78): one variant type per object/`$ref` alternative, a bare-name discriminator enum
(one member per variant, F78-1) and a `- union:` in `<Union>.aiml`, with the property typed
`ptr<Union>`. A scalar `oneOf`/`anyOf` alternative aborts with a clear message (a union member must
be a model, F78-8). Also the per-type split + barrel; the implicit-hook wiring; the `gen-hooks` CLI.

Consuming generated models: a program that spans three or more AIML files must, by the project
composition lint (spec/21 §6.2), have `main` instantiate a cross-file **class**. Generated types
are data `model`s, not classes, so an entry point that only imports and uses generated models (the
common case once a schema splits into several type files) should mark its entry file
`# static-check: off`, or wire the models through a classgroup. Making that lint treat generated
model usage as composition is a candidate follow-up.

A generated model whose property is a union (`ptr<Union>`) round-trips through
`sys.serialize`/`sys.deserialize` (spec/78 §6): the active variant serialises with a readable
`"__type"` discriminator and deserialisation rebuilds the box, and the box is released at scope
exit, incl. the active variant's own heap (spec/78 Slice 3). Structured read of a union field uses
a visitor + `{ dispatch }` (spec/78 §4), not a direct `cast`.

Since 2026-12-14 (F77-8 … F77-12): pointers into a larger document, `stem`, nullable
alternatives, shape-less values, aliases for foreign keys, merge mode, and the release / venv
location of the generator.  Names from `$ref`s keep their case (`CreateTilesetResponse`, not
`Createtilesetresponse`).  Tested with the official PixelLab OpenAPI document and the JSON Schema
of the Anthropic SDK's `BetaMessage` in `tests/schemagen/run.sh` (as small stand-ins).

A generated union field also deep-copies (`{clone}`) and round-trips through the binary wire /
aiondb persistence (encode/decode), spec/78 §6 F78-7b.

Deferred: a user-facing `out` override for the split location; remote/`$id`-based `$ref`; a union
whose discriminator is an API's own key (`"type": "text"`) rather than `__type`; and a list of
unions in `sys.deserialize`.

Tests: `tests/schemagen/run.sh` (two schemas → generate split + barrels → import → build →
`sys.serialize` round-trip, covering nested objects, `$ref`, `allOf`, `additionalProperties` and
`enum`; a `oneOf`→union schema that builds and runs — construct / `is` / `type_of` / rebind on the
union field; `gen-hooks`; a scalar `oneOf` aborts cleanly).
