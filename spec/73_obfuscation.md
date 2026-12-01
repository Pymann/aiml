# Code obfuscation — opaque branches and staged `--obfuscate` (draft 2026-11-30)

Status: **draft**, not yet decided.

The case: a compiled aiml program ships to a machine its author does not control (a customer, a
field device), and the author wants the valuable part — a classgroup, a pipeline — to be expensive
to read back.  spec/68 §11 and the strip of the release (bin/aiml without DWARF, internal symbols
gone) already raise that cost for free; this spec is the next step, and only that step.

**Scope, stated up front so nothing here is oversold.**  Obfuscation raises the cost of *static*
reverse engineering — reading the binary without running it — and nothing more.  It is not
secrecy.  The CPU executes cleartext, so the real code and every key it holds are in RAM while the
program runs; an attacker who runs the binary under a debugger, traces it, or dumps its memory sees
the live path regardless of what is written here.  Keeping a secret from the machine's owner needs a
hardware enclave or a server split, which this spec does not address.  What this spec buys is time
against the static pass, at as close to zero run-time cost as the technique allows.

## 1. The flag, the levels and the scope

- **F73-1** **Where it comes from.**  `obfuscate` in a build configuration (spec/68 §7, F68-81) —
  `aiml build` hands it to every `.aiml` compile of that configuration — or `--obfuscate <n>` on the
  compiler's command line (the command line wins).  The value is `0`..`2`; the default is `0`, no
  obfuscation.  It is per configuration, so the same files build plain or obfuscated from different
  configurations (spec/68 §7.6, `extends`; the same pattern as a licence `define`, spec/72 §1).
- **F73-2** **The levels are cumulative.**
  - `1` — data only: string and large-constant encryption (decrypted on first use), and instruction
    substitution.  Cheap, applies to the whole compilation, changes no control flow.
  - `2` — `1` plus control-flow obfuscation on *marked* code (§3): opaque branches (§2),
    control-flow flattening, and indirect calls that break the static call graph.

  Code virtualization (lowering a function to a bespoke bytecode interpreter) is **deliberately not
  part of this spec and not planned.**  It is the strongest static defense but costs an order of
  magnitude or more in run time, which is the wrong trade for a language whose point is performance;
  if it is ever revisited it gets its own spec and its own justification.
- **F73-3** **Selective scope beats the level, marked with the existing decorators.**  A function
  carries `decorator: [obfuscate]` to force obfuscation on or `decorator: [no_obfuscate]` to force it
  off, whatever the level; both are added to the built-in decorator registry (spec/55, §Built-in
  Decorators).  Unlike `vocab`, `obfuscate` does not wrap the return value — it marks the whole
  function body for the passes of §2, and composes with any other decorators (it is applied last, to
  the already-decorated body).  A whole classgroup is marked through a configuration glob
  `obfuscate_scope` (spec/68 §7) over its names, because a decorator attaches to one `def:`.  Level
  `2` applies its control-flow work *only* to marked code.  This is deliberate: flattening and
  indirect calls cost run time (§2's opaque branches are the exception), so the author pays only
  where the IP sits.
- **F73-4** **A seed makes builds reproducible and diverse.**  `--obfuscate-seed <hex>` (or
  `obfuscate_seed` in the configuration) seeds every random choice below.  A build with a fixed seed
  is byte-reproducible; two builds with different seeds differ in every obfuscated construct.
  Diversity is a requirement, not a nicety: without it an attacker writes one deobfuscator against
  one build and it generalizes to all of them.  A build with no seed set draws one and records it in
  the build metadata (spec/68) so the build can be reproduced.

## 2. Opaque branches

The core of level `2`, and the one construct that is practically free at run time.  An opaque branch
is a conditional whose outcome is fixed for every reachable program state but which static analysis
cannot fold away, guarding a block that therefore never runs (or, F73-14, runs to the same result).

- **F73-10** **What is inserted.**  At a chosen site the compiler emits `if (p) { <cold> }` where
  `p` is an *opaque predicate* that is false for every reachable state, and `<cold>` is a decoy
  block (bogus computation, or F73-14).  The live program is unchanged.
- **F73-11** **No run-time cost on the live path.**  The cold block is marked unlikely
  (`llvm.expect`, `__builtin_expect(..., 0)`) so codegen lays it out of line in a cold section: the
  hot path falls through, the branch predictor pins it after warm-up, and the decoy body never
  enters the instruction cache.  The only cost is evaluating `p`, which F73-12 drives toward zero.
- **F73-12** **The predicate must be load-bearing, not bolted on.**  `p` is derived from a value the
  live code *already computes* — an existing load — through an invariant that provably holds for all
  reachable states.  Two consequences: the marginal cost is a compare on a value already in a
  register (no new load), and the branch cannot be removed by pattern-matching without touching real
  code.  Permitted sources include a managed object's RC header (spec/61 §4.1; e.g. `refcount` is
  never the sentinel, a live object's header tag is one of the known kinds), a container's length
  field (`len >= 0`), a type/vtable pointer, and a function or data address (unknown statically under
  ASLR).  Forbidden: a predicate over fresh constants only (`5 > 7`, `x*2 == x+x`) — those an SMT
  solver folds in one step, which is the failure this feature exists to avoid.
- **F73-12a** **The predicate is MBA-encoded (stage 2), to resist a solver.**  A predicate that is
  a *known* identity — the stage-1 `((x*(x+1))&1)==1` — an SMT solver proves false in one step, so a
  symbolic deobfuscator prunes the branch at only a constant cost (the decompile-cost measurement
  showed ~2–3×).  So the predicate is built as a mixed boolean-arithmetic (MBA) tangle instead: from
  the exact bitvector identity `a + b == (a ^ b) + ((a & b) << 1)`, a depth-nested expression that
  evaluates to 0 for every input (hence the branch is still always-false, F73-13) but that naive
  simplifiers cannot reduce and a solver must grind through.  The depth scales with density (F73-17:
  low 2, medium 3, high 5).  Inputs derive from the volatile value of F73-12, so nothing folds to a
  constant 0 at compile time.  Measured effect: where stage 1 was symbolically stripped in ~8 s with
  every real path recovered, the depth-5 MBA form exhausts an angr+z3 budget (60 s / 3000 steps)
  after 14 steps with no path recovered — a bounded symbolic attacker does not finish.
- **F73-12b** **Polymorphic zero + runtime operands (stage 4), against a source-informed attacker.**
  A single fixed identity (stage 2/3) has two weaknesses once the attacker has the compiler source:
  it is one peephole to match, and — because its value is independent of any input — the attacker can
  pin the scaffold global to any constant and let `-O2` fold the whole thing away (measured: stage 3
  collapses to the plain function in ~0.3 s).  Stage 4 answers both.  The always-zero value is no
  longer one identity but a *structurally random* composition: a family of zero-templates (five exact
  bitvector identities) combined by zero-preserving combinators (`+ - ^` of two zeros, `* & <<` of a
  zero), the choices drawn from the seed so the shape differs per site.  It stays correct by
  construction — every node is 0 for all operands, so behaviour is preserved with no solver needed
  (F73-13/F73-18).  Operands are drawn from a pool that includes genuine runtime values (integer
  function arguments), so pinning the global no longer makes it constant-foldable.  Measured on the
  same function: the pin-the-global + `-O2` attack that reduced stage 3 to the 8-instruction plain
  form leaves stage 4 at 61 instructions.
  **Honest ceiling.**  The template/combinator set is finite and, with the source, known: a determined
  attacker can implement those ~11 rewrite rules and fold any composition of them (bounded one-time
  effort, then seconds of CPU per binary).  Stage 4 raises the attacker's cost from "a stock optimiser,
  no custom code" to "implement the known rule set" — it does not make deobfuscation compute-bound.
  Doing that against a source-informed attacker needs an *unbounded / parameterised* identity family.
- **F73-12c** **Parameterised linear-MBA zero (stage 5, prototype).**  Instead of a fixed template, a
  zero node can be a random integer combination of bitwise basis functions — over `{x, y, x&y, x|y,
  x^y}`, any `alpha*(x+y-2(x&y)-(x^y)) + beta*((x|y)+(x&y)-x-y)` is identically 0.  The coefficients
  are arbitrary, so the result is not a named identity a finite peephole set matches; recognising it
  as zero needs general linear-MBA (null-space) analysis.  It is verified identically zero on every
  truth-table row at compile time and falls back to a fixed template otherwise, so it can never
  miscompile.  Measured (same function, after `opt -O2`): plain 8, stage-4 134, stage-5 246 as
  compiled; after the pin-the-global attack, plain 8, stage-4 61, stage-5 94 — the arbitrary
  coefficients resist the stock optimiser's reassociation where the fixed templates partly folded.
  **Remaining ceiling.**  This is *linear* MBA, which dedicated simplifiers (MBA-Blast, GAMBA, SiMBA)
  crack by exactly that null-space analysis.  So stage 5 forces a source-informed attacker from "a
  stock optimiser" past "11 hand rules" to "deploy a real MBA simplifier" — a further step of their
  time, still not a wall and still not compute-bound.  Non-linear/permutation MBA raises it again and
  is itself under active attack in the literature.  The honest bottom line is unchanged: against an
  attacker who holds the compiler source, software obfuscation buys time, not secrecy (§3, F73-20);
  real secrecy needs a hardware enclave or a server split.
- **F73-13** **The invariant must be true, or it is a miscompile.**  The compiler may insert an
  opaque branch only from an invariant it can prove, from the same facts the optimizer already
  establishes (type, nullness, range, sentinel values).  A predicate that *could* be true for some
  reachable state is forbidden — a false positive here changes observable behavior.  The usable set
  is therefore conservative and compiler-proven, never guessed.
- **F73-14** **Equivalence variant (stronger).**  Instead of a decoy, the guarded block may recompute
  the live block's result by a different instruction sequence.  Then "the branch never fires" does
  not let an attacker dismiss it, because both arms look like real work.  Still zero observable
  effect, since the result is equal by construction.
- **F73-14a** **Entanglement — the obfuscation on the live path (stage 3).**  The branches of
  F73-10..13 are *dead* code; a deobfuscator that proves a predicate dead can delete the whole guarded
  block without touching the real program — a cheaper attack than full solving.  Entanglement denies
  it: a live integer value `v` is rewritten to `v + z`, where `z` is a fresh MBA-zero (F73-12a).  At
  run time `z == 0`, so `v + z == v` and behaviour is unchanged (F73-18); but the real result now
  flows through the MBA computation, so a tool cannot remove it without first proving `z == 0` — the
  same hard problem the predicate poses, now on code that cannot simply be pruned as dead.  Implemented
  with the standard replace-all-uses idiom (fix the self-reference afterwards); site count and MBA
  depth scale with density (F73-17).  Measured: the symbolic budget is already exhausted at stage 2,
  so this does not lower the solver's path count further — its value is structural, resisting the
  dead-branch-elimination attack that stage 1/2 leave open.  Correctness verified across i8/i16/i32/i64,
  loops, nested branches and inter-function calls, every density and seed: output byte-identical to the
  plain build.
- **F73-15** **What the cold block contains.**  The decoy is *synthesized to look like the function
  around it*, never a fixed marker — a fixed body (an `abort`, a constant store, one repeated shape)
  is the signature an attacker strips in one pass, so it is forbidden.  The compiler builds the decoy
  from material already in scope: calls to functions the program really has, reads and arithmetic
  over the function's own live values and types, in the proportions of the surrounding block.  Three
  rules bound it: (a) **harmless** — the block has no observable effect even if a tampering attacker
  forces the branch: no writes to live state, no I/O, no raise, no call with side effects; it
  computes into values that are then dropped (or, F73-14, into the proven-equal result).  (b) **no
  new externals** — it introduces no call or symbol the plain build did not already reference, so it
  adds no fresh anchor.  (c) **type-correct** — it is real, compilable IR, not garbage bytes, so a
  disassembler cannot cheaply tell it from live code.
- **F73-16** **Diversity per site.**  Each insertion site draws from the seed (F73-4) a different
  invariant source (F73-12), predicate shape and decoy form; no two sites are byte-identical, so one
  recovered pattern does not generalize.
- **F73-17** **How much is inserted — noise versus protection, and a budget.**  Two separate dials,
  and the spec is blunt about what each buys.  **Density** (`obfuscate_density`: `low` / `medium` /
  `high`, default `medium`) sets how many opaque branches per block.  Density adds *volume* — decoy
  code and noise — and by itself hides nothing real; a reader who prunes the branches is left with
  the untouched live code.  What actually conceals logic is **scope** (F73-3: which real code is
  marked) together with flattening and the equivalence variant, which move real work into
  cold-looking structure.  So density is the cheap "make it bigger" knob and must not be sold as
  more.  A **size budget** caps it: `obfuscate_max_growth` (default ×1.5 of the marked code's size,
  hard cap configurable) bounds total inserted bytes; past the cap the compiler stops inserting and
  warns rather than ballooning the binary.  There is no run-time budget because §2's branches are
  free on the live path (F73-11); the only cost paid is size.
- **F73-18** **Behavior is preserved exactly.**  An obfuscated build produces the same outputs, the
  same side effects in the same order, and the same raised errors as the plain build.  Obfuscation
  touches neither the observable state nor timing beyond the noise of extra cold code.

## 3. What this spec does **not** give (normative, so no one relies on it)

- **F73-20** **Not secrecy against a running attacker.**  See the scope note above: dynamic analysis
  and memory extraction see the real path.  A claim that an obfuscated binary hides a key or an
  algorithm from the machine's owner is out of scope and unsupported.
- **F73-21** **Not anti-tamper on its own.**  Nothing here stops an attacker from patching the binary
  (e.g. forcing an opaque branch).  Self-checksumming and anti-debugging are a separate concern and a
  later spec; obfuscation is weaker without them.
- **F73-22** **Obfuscation implies the strip.**  A level `>= 1` build strips internal symbols and
  sets hidden visibility on everything but the declared exports (the release strip of spec/68 §11,
  F68-152, tightened from `--strip-debug` to a full strip of non-exported names).  Named runtime
  calls are the strongest anchor a reader has; obfuscation that leaves them is half-done.

## 4. Build integration

- **F73-30** **Part of the cache key.**  The obfuscate level, the scope, the density and the seed
  join the import/compile cache key (spec/72, the defines key), so an object cached from a plain or
  differently-seeded build is never reused for an obfuscated one.
- **F73-31** **Off under sanitizers and debug builds.**  A build with debug info, or any sanitizer
  (ASan/UBSan/valgrind target), forces `obfuscate=0` and warns.  The verification gates must read
  clean IR with line numbers (the same reason the release strip runs *after* the gates in CI,
  spec/68 §11); obfuscated code is never the code under test.
- **F73-32** **Recorded.**  The build metadata records that the artifact is obfuscated, at which
  level and under which seed, so a release is reproducible and an unobfuscated debug build of the
  same commit is available for a crash report.

## 5. Tests (to write before the implementation)

The suite must show, across the corpus: an obfuscated build (each level) produces byte-identical
*output* to the plain build on every example; the inserted opaque branches are never taken (a
coverage run reports the cold blocks at zero); the predicate adds no load the plain build did not
already have (an IR check on a marked function, within the density budget); two seeds produce
different binaries from the same source, and one seed reproduces byte-for-byte; a sanitizer build of
an `obfuscate=2` configuration is identical to the plain sanitizer build and emits the warning;
`no_obfuscate` on a function leaves its IR untouched at level `2`; and a forbidden constants-only
predicate never appears (a negative check on the pass's own output).  Per the project's rhythm —
spec, then tests, then the pass — none of §1–§4 is implemented until these are written and red.
