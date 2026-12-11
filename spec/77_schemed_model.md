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
| `type: array`, scalar `items` | `list<T>` |
| nested `object`, `$ref`/`$defs`, `allOf`, `additionalProperties`, `enum` | one type (one file) each / merge / `map<string:T>` / aiml `enum` |
| `oneOf` / `anyOf` | a type union — a new aiml type kind, designed separately; until it exists these are rejected |

- **F77-6** A model name comes from the entry's `type`, else the schema's `title`
  (PascalCased), else the file stem. It must satisfy the three-character identifier rule
  (spec/49 §23). Property names that break aiml's rules are given an `alias` (spec/15) so
  `sys.deserialize` still reads the foreign key.
- **F77-7** **One file per type.** A schema that yields several types (nested objects, `$ref`
  definitions) writes one file per type under `<out_dir>/<stem>/` plus a barrel
  `<out_dir>/<stem>.aiml` that imports them; the program's import path stays
  `<out_dir>/<stem>.aiml` whether or not the schema was split.

## 5. Slice 1 (this version)

Implemented now: a flat top-level object with scalar (`string`/`integer`/`number`/`boolean`)
and scalar-array properties → a single `<out_dir>/<stem>.aiml` model; the `gen-hooks` CLI; the
implicit-hook wiring. Not yet: nested objects, `$ref`/`$defs`, `allOf`, `additionalProperties`,
`enum`, the per-type split/barrel, aliases for short keys, and the type union for
`oneOf`/`anyOf` — each aborts with a clear message rather than emitting a wrong model. Shipping
`lib/hooks/schemagen.aiml` inside the release tarball and venv (so F77-4's installed path
resolves without `$AIML_SCHEMAGEN`) is a packaging follow-up.

Tests: `tests/schemagen/run.sh` (schemed_model → generate → import → build → `sys.serialize`
round-trip; `gen-hooks`; an unsupported `oneOf` aborts cleanly).
