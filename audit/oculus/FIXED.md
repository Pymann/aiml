# Oculus findings — fixes applied on this branch

Branch: `audit/oculus-fixes` (off `masterv2`).

## Scope and safety rule

aiml could not be compiled in the triage environment (no LLVM-23 toolchain), so
this pass was deliberately restricted to changes that are **provably
compilation-safe and semantics-preserving by inspection**. That means one rule:

- **OC-0109** — *"this body is a single statement without braces; put it in `{ }`"*

Wrapping an existing single controlled statement in braces cannot change
behaviour or break compilation. Every edit was read in context before applying,
and brace balance was verified per file.

Rules that *could* be real improvements but carry compile/semantic risk without a
build — `OC-0337` (`NULL`→`nullptr`), `OC-0044` (literal-suffix case), `OC-0260`
(add `const`), `OC-0254` (cast rewrites), `OC-0352` (initialise at declaration) —
were **not** applied blind. They are left for a pass that can compile and test.

## Fixes

43 `OC-0109` findings fixed across the AST builder layer:

| File | OC-0109 findings fixed |
|------|----------------------:|
| `src/core/ast/alias_builder.cpp` | 7 |
| `src/core/ast/cascade_class_builder.cpp` | 7 |
| `src/core/ast/modular_builders.cpp` | 7 |
| `src/core/ast/groupmethods_builder.cpp` | 7 |
| `src/core/ast/service_builder.cpp` | 9 |
| `src/core/ast/interface_builder.cpp` | 6 |
| **total** | **43** |

Each change is of the form:

```cpp
// before
if (depth == 0) builder->popState();
if (currentKey == "name") node_->name = value;

// after
if (depth == 0) { builder->popState(); }
if (currentKey == "name") { node_->name = value; }
```

The `else if` key-dispatch chains in these builders (the bulk of the count) were
braced the same way, one clause at a time.

## Verification done here

- Brace balance (`{` vs `}`) confirmed equal before and after in every file.
- `git diff` confirms the edits add only brace pairs around pre-existing
  statements; no statements moved, added, or removed.

## Verification still required

- A real `aiml build` of masterv2 with these files, to confirm the tree still
  compiles (expected: trivially yes) and tests pass.
