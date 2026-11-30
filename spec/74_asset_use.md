# Asset-use decorator — declaring dynamically-addressed assets (draft 2026-11-30)

Status: **draft**, not yet decided.  Partially implemented: §1 (the parameterised decorator
parses), §2/§3 (folder and manifest forms resolve) and §3a (a missing path, an empty-of-kind folder
and a manifest stem with no asset each fail the build, all reported) are in; §3b (unused-asset info),
the mark-used / tree-shake hook (F74-7) and the `.d` build dependency (F74-7) are not yet built.

The case: the asset registry (spec/44_7) knows an asset is *used* only when the code names its
stem as a string literal — `gl.tex("golem")` — which the compiler checks against the store.  A
program that builds the stem at run time (`gl.tex("card_" + id)`, a loop over a deck) names no
literal, so the compiler cannot see that those files are referenced: it cannot validate that they
exist, and a future asset tree-shake would have no reason to keep them in the bundle.  Today the
whole `asset_directory` is scanned and shipped, so nothing breaks yet — but the dependency is
invisible, typos in the asset set surface only at run time, and selective bundling is blocked.

This decorator lets a function declare, at its definition, which assets it reaches dynamically: a
**kind** and a **path**.  The compiler then treats those assets as used, records the dependency, and
validates that the stems it was promised actually exist.

## 1. The decorator

- **F74-1** **A parameterised decorator.**  `decorator: [{ uses_assets: [<kind>, <path>] }]` on a
  `def:` (spec/55).  This is the first decorator that takes arguments, so it extends the registry
  syntax of spec/55: a decorator entry is either a bare name (`vocab`, `obfuscate`) or a
  single-key map whose key is the decorator name and whose value is its argument list.  `uses_assets`
  may appear more than once on a function (several kinds or folders), and composes with any other
  decorator.
- **F74-2** **The two parameters.**
  - `<kind>` — an asset kind from spec/44_7 §"Asset kinds": `texture`, `audio`, `shader`, `font`,
    `data`, `mesh`.  *(Open question: accept a concrete extension such as `png` as a narrower form,
    or only the kind?  `png` → texture is unambiguous; `jpg` and `png` are both texture, so a kind is
    the coarser, canonical spelling.  The draft takes the kind and treats `png` as a synonym for
    `texture` to be decided.)*
  - `<path>` — a path **relative to an asset root** (the `--asset-roots` / `asset_directories` of
    spec/44_7), naming either a folder or a manifest file; §2 and §3.  A path outside every asset
    root is a compile error (it could not be bundled).

## 2. Path is a folder → the folder counts as used

- **F74-3** **Every asset of `<kind>` in the folder is used.**  `uses_assets: [texture, "cards/"]`
  declares that the function reaches, by a run-time-built stem, any texture under `cards/`.  Each
  such file's stem is marked used (so a future tree-shake keeps it, spec/44_7) and the folder joins
  the function's compile dependency set — the `.d` depfile (spec §build) lists it, so adding or
  removing a file there triggers a rebuild.
- **F74-4** **Files of another kind in the folder are untouched.**  A `cards/` that also holds a
  `.json` is not swept in by `[texture, "cards/"]`; only the texture-kind files are.  A second
  decorator declares the other kind.  *(Open question: recurse into sub-folders, or one level only?
  Draft: recurse, matching how the scanner walks roots.)*

## 3. Path is a file list → a manifest asset whose stems are validated

- **F74-5** **The list is itself an asset, and names stems of `<kind>`.**  When `<path>` is a file
  rather than a folder, it is a manifest: a `data` asset (spec/44_7, `io.read_asset`) with one stem
  per line.  `uses_assets: [texture, "deck.list"]` says every stem in `deck.list` must exist in the
  texture store — i.e. its word-stems should resolve as, e.g., `png` (F74-2).  The listed stems are
  marked used; the manifest file itself counts as a used `data` asset.
- **F74-6** **Why a list and not only a folder.**  A folder says "anything here may be used"; a
  manifest says "exactly these, and they must be present."  The manifest is the stronger promise —
  it catches a renamed or deleted asset at compile time — and it lets the used set be a subset of a
  shared folder.

## 3a. Missing assets fail the build

- **F74-10** **A declared asset that is not there is a compile error, and no output is produced.**
  This is the core guarantee of the decorator: what a function declares it uses must exist at
  compile time, or compilation stops.  Concretely:
  - a `<path>` (folder or manifest) that does not exist, or lies outside every asset root, ends the
    build (F74-2);
  - in the manifest form (F74-5), every stem that has no matching asset of `<kind>` is reported —
    **all** of them, each naming the manifest, the line and the missing stem, not just the first —
    and compilation fails.  This is the same class of error as a bad string literal in `gl.tex`
    (spec/44_7 §errors), raised to the whole declared set.
  - *(Open question, F74-4a: a folder form that resolves to zero assets of `<kind>` — empty or all
    of another kind.  Treat as an error ("declared used, nothing there") or a warning?  Draft: error,
    for the same reason — a declaration that matches nothing is almost certainly a wrong path.)*
- **F74-11** **Reported like every other static-analysis error.**  The messages go through the
  normal diagnostic path (spec/49) — location first, machine-readable under `--check` — so a build
  tool and an editor surface a missing asset exactly as they surface a type error.  Because it
  prevents compilation, a missing asset can never reach a release or a kontor upload.

## 3b. Unused assets are reported as info

- **F74-12** **An asset no one uses is reported — info, not an error.**  The flip side of the used
  set: an asset present in a scanned root (spec/44_7) that nothing references — no string-literal
  `gl.tex("stem")`, no `uses_assets` folder or manifest covering it — is reported at **info**
  severity (spec/49), one line per asset, naming the file and its kind.  It never fails the build:
  an unused asset is a hint ("ship less, or you forgot to wire it up"), not a defect, and a project
  may legitimately carry assets it does not reference yet.
- **F74-13** **Why info and why it pairs with the decorator.**  Without `uses_assets`, every
  dynamically-addressed asset would look unused (no literal names it), so the report would be all
  noise; the decorator is what makes "unused" meaningful — it tells the analysis which
  dynamically-reached assets are, in fact, used.  The info list is therefore the raw material for a
  later asset tree-shake (F74-7): what it names is what a shake would drop.  *(Open question: on by
  default, or behind a flag / `--check`?  Draft: on under `--check` and as info in a normal build,
  quiet enough to ignore, like an unread-define warning (spec/72); never in a release build, which
  is non-interactive.)*

## 4. Effect, and what it is not

- **F74-7** **Used, validated, depended-on.**  The decorator's three effects: the named assets count
  as used for any usage analysis (today a no-op beyond bundling-everything; the hook for a later
  tree-shake); the manifest form validates existence at compile time; and the path joins the build
  dependency set so the artifact rebuilds when the asset set changes.
- **F74-8** **Not a loader.**  The decorator declares a dependency; it does not open files or change
  what the function does at run time.  The function still calls `gl.tex(stem)` itself.  Behaviour is
  unchanged — this is a compile-time declaration only.
- **F74-9** **Not a substitute for a literal.**  Where a stem *is* a literal, `gl.tex("golem")`
  stays the right thing — the compiler already validates it.  `uses_assets` is for the dynamic case
  the literal check cannot reach.

## 5. Open questions (to settle before "decided")

- `<kind>` spelling: kind only, or a concrete extension (`png`) too (F74-2)?
- Folder recursion: deep or one level (F74-4)?
- Manifest format: one stem per line only, or allow comments / blank lines / a kind column?
- Does a declared-but-unread `uses_assets` (no dynamic `gl.tex` in the body) warrant a warning, as an
  unused define does (spec/72)?

## 6. Tests (to write before the implementation)

A folder form marks its textures used and ignores a `.json` beside them (F74-3/4); a manifest form
compiles when every listed stem resolves; a manifest with three missing stems fails the build and
**all three** are named (F74-10), with **no object or artifact emitted**; a `<path>` that does not
exist, or lies outside every asset root, is refused (F74-2/F74-10); the errors appear in the
`--check` machine-readable output (F74-11); an asset nothing references is reported at info and does
**not** fail the build, while one covered by `uses_assets` is not reported (F74-12/13); the declared
path appears in the `.d` so a rebuild is triggered (F74-7); and behaviour of a program is
byte-identical with and without the decorator when all assets are present (F74-8).
