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

## 3. Build integration

- **F77-3** When a config declares `schemed_model`, the bundled generator runs as an **implicit
  `pre_compilation`** step, **before** any user `pre_compilation` hook — so that hook and the
  compile see the generated files. It is wired automatically; the user does not set
  `pre_compilation`.
- **F77-4** The generator is located as: `$AIML_SCHEMAGEN` if set, else `lib/hooks/schemagen.aiml`
  relative to the running compiler (installed `bin/aiml → ../lib`, or the build tree). It runs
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
| `additionalProperties: T` | a field `additional` of `map<string:T>` |
| `enum` | its base scalar type (string enum → `string`, integer enum → `i64`), value-preserving |
| `oneOf` / `anyOf` | a type union (spec/78): each alternative → a variant type (its own file), plus a discriminator enum and a `- union:` in `<Union>.aiml`; the field is `ptr<Union>`. Alternatives must be objects or object `$ref`s — a scalar alternative is rejected (a union member must be a model, spec/78 F78-8) |

- **F77-6** A model name comes from the entry's `type`, else the schema's `title`
  (PascalCased), else the file stem. A nested inline object's type name is the parent name +
  PascalCased key. Names must satisfy the three-character identifier rule (spec/49 §23); a
  shorter property key is rejected for now (an `alias`, spec/15, comes with the type union work).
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

A generated union field also deep-copies (`{clone}`) and round-trips through the binary wire /
aiondb persistence (encode/decode), spec/78 §6 F78-7b.

Deferred: aliases for property keys shorter than three characters; a user-facing `out` override for
the split location; remote/`$id`-based `$ref`; and shipping `lib/hooks/schemagen.aiml` inside the
release tarball and venv so F77-4's installed path resolves without `$AIML_SCHEMAGEN` (a packaging
follow-up).

Tests: `tests/schemagen/run.sh` (two schemas → generate split + barrels → import → build →
`sys.serialize` round-trip, covering nested objects, `$ref`, `allOf`, `additionalProperties` and
`enum`; a `oneOf`→union schema that builds and runs — construct / `is` / `type_of` / rebind on the
union field; `gen-hooks`; a scalar `oneOf` aborts cleanly).
