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

## Second pass (`oculus/fixes-3`): findings that are defects

Every finding below was read in its code first; none was a false positive.

| Rule | Findings | What was wrong | Fix |
|------|---------:|----------------|-----|
| OC-0422 | 43 | `malloc`/`calloc`/`realloc` result written through without a null test (out of memory = write through null) in 13 runtime files | `src/sys/checked_alloc.h`: `aiml_xmalloc`/`aiml_xcalloc`/`aiml_xrealloc` end the process with a message instead |
| OC-0326 | 3 | dead stores: `was_down` in `aiml_input_action_pressed`, `isClass` in `buffer_impl.h`, `p = line_end` before `break` in the YAML tokenizer | removed (behaviour unchanged) |
| OC-0010 | 2 | `return false` after `_exit(1)` in `db_runtime.cpp`; `(void)aimlName` after a `return` in `builtin_registry.cpp` | removed / moved before the `return` |
| OC-0442 | 1 | `arena_alloc`: `n_floats + 15` and `n_floats * sizeof(float)` can wrap for a huge request, the capacity test then passes | requests larger than the arena go to the malloc fallback first |
| OC-0270 | 1 | `pickLoc` returned a `const YAML::Node&` to its parameter, which a temporary can bind to | returns `YAML::Node` by value (a cheap handle) |
| OC-0022 | 9 | `"\033[33m"`: the octal escape is not terminated (`log_runtime.cpp`) | `"\033" "[33m"` (same bytes) |

| OC-0239 | 7 | allocation results stored and never tested (`rmd160_hash`, MHA backward, font baking) | `aiml_x*` helpers as above |
| OC-0214 | 3 | `errno = 0` came before an `isspace`/`fail_value` call, not right before `strtoll`/`strtoull`/`strtod` | moved right before the conversion |
| OC-0206 | 2 | `getenv` results kept across later `getenv` calls, which may overwrite them (`AIML_MEM_DIFF_*`) | copied into `std::string` at once |
| OC-0438 | 7 | `sqrtf`/`logf` arguments not shown to be in the domain (`eps` and `n_heads` come from the caller) | clamped with `fmaxf` (no change for valid input) |

| OC-0237 | 18 | static functions nothing calls (17, plus `mat4_mul` and `isUnsignedElem`, which only those used) | removed; `interval_cached` is used by the WASM build only and is now defined there only |

`OC-0237` on 27 functions with external linkage was **not** acted on: AIML calls
its runtime by constructed names (`"aiml_regex_" + name`, `"aiml_" + kind +
"_handle_incref"`), which Oculus does not see yet. That is an Oculus false
positive and is fixed there.

Oculus false positive found, to be fixed in Oculus: `OC-0216` in
`ws_runtime.cpp` `hs_blocked` (errno tested at the top of a static helper whose
every caller calls `recv`/`send` right before it); the rule starts every function
with "errno not fresh".

Not changed, with reason: `OC-0445` (`aiml_math_ivec2_div` divides by an unchecked
`s`) needs a decision what integer division by zero does in AIML; `OC-0424`
(37 casts to a stricter alignment) are header-before-payload layouts whose
alignment the allocator guarantees; `OC-0096` (120) is not undefined behaviour
(`a[n++] = x` changes two different objects), it is a style rule.
