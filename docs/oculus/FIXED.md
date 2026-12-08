# Oculus findings — fixes applied

Branch: `oculus/fixes-2` (off `masterv2`).

## Scope and safety rule

aiml could not be compiled in the triage environment (no LLVM-23 toolchain), so
this pass is restricted to changes that are **provably compilation-safe and
semantics-preserving by inspection**. That means one rule:

- **OC-0109** — *"this body is a single statement without braces; put it in `{ }`"*

Wrapping an existing single controlled statement in braces cannot change
behaviour or break compilation. Every edit was read in context first, and brace
balance was verified per file (accounting for `{` inside string literals such as
`"${"`).

Rules that *could* be improvements but carry compile/semantic risk without a
build — `OC-0337` (`NULL`→`nullptr`), `OC-0044` (literal-suffix case), `OC-0260`
(add `const`), `OC-0254` (cast rewrites), `OC-0352` (initialise at declaration) —
were **not** applied blind. They are left for a pass that can compile and test.

## Fixes on this branch

36 `OC-0109` findings fixed across the AST builder layer:

| File | OC-0109 fixed |
|------|--------------:|
| `src/core/ast/cascade_builder.cpp` | 5 |
| `src/core/ast/control_flow_builder.cpp` | 5 |
| `src/core/ast/material_builder.cpp` | 5 |
| `src/core/ast/root_state.cpp` | 5 |
| `src/core/ast/enum_builder.cpp` | 8 |
| `src/core/ast/groupinterface_builder.cpp` | 4 |
| `src/core/ast/extern_builder.cpp` | 4 |
| **total** | **36** |

Each change is of the form:

```cpp
// before
if (currentKey == "name") node_->name = value;
if (depth == 0) builder->popState(); else depth--;

// after
if (currentKey == "name") { node_->name = value; }
if (depth == 0) { builder->popState(); } else { depth--; }
```

## Vendored libraries as system headers

`src/sys/audio_runtime.cpp`, `src/sys/gltf_runtime.cpp` and
`src/core/yyjson_wrapper.cpp` include miniaudio, cgltf and yyjson through
`*_third_party.h` wrappers with `#pragma GCC system_header` (see
`FALSE-POSITIVES.md` §1). A quoted include found next to the including file
cannot be made a system header from the command line (`-isystem` and
`--system-header-prefix` do not apply to it), so the mark sits in the source.
The vendored files are unchanged. Expected effect on the next run: the 25,862
findings in the three headers are gone, three `OC-0363` appear.

## Oculus workflow after the exodus retirement

Since #54 masterv2 builds aiml with aiml; `oculus.yml` still installed exodus and
ran `tools/ci/fetch_pinned_debs.py`, which #54 removed, so every Oculus run since
then failed in "Fetch pinned dependencies". The workflow now seeds aiml from
kontor like `ci.yml` and records `aiml build -c exodus.json` under Bear. The
compilation database keeps only aiml's own translation units: the OpenSSL that
`aiml build` compiles in `__exodus_cache/git` is left out, like `yyjson.cpp`.

## Already fixed on masterv2 (not in this branch)

An earlier pass fixed 43 more `OC-0109` findings in six other AST builders
(`alias_builder.cpp`, `cascade_class_builder.cpp`, `modular_builders.cpp`,
`groupmethods_builder.cpp`, `service_builder.cpp`, `interface_builder.cpp`).
Those landed on masterv2 via PR #54. This report was generated before that merge,
so it still lists them; they are not re-fixed here.

## Verification done here

- Brace balance (`{` vs `}`) confirmed unchanged-delta before/after in every file
  (the only imbalance is a pre-existing `{` inside the `"${"` string literal).
- `git diff` confirms the edits add only brace pairs around pre-existing
  statements; no statements moved, added, or removed.

## Verification still required

- A real `aiml build` of masterv2 with these files, to confirm the tree still
  compiles (expected: trivially yes) and tests pass.
