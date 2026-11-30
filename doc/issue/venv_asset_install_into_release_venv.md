# `aiml venv … asset install` cannot install into a venv unpacked from a release

**Discovered:** 2026-11-30 — `datacreatures`, moving 1069 assets out of the repo
into kontor as an asset package (spec/68 §9).
**Severity:** High. `asset install` is unusable in exactly the situation it was
built for: CI that fetches the compiler from kontor and then its assets.
**Affected:** `v1.0.2.12` and `v2.0.0.5` (both carry §9; the current working
branch does not carry the feature at all). Any venv created by unpacking
`generic/aiml/<version>/aiml-x86_64-linux.tar.gz` — which is how dc_traincorp
and datacreatures build.
**Status:** Fix on `fix/venv-asset-install-release` (off `origin/master`,
which is v1.0.2.12): `writeText` creates its parent, the install creates
`recordsDir(root)`, and `ec` is cleared before the copy so the message names
the real error. Spec clause added to F68-126, regression test in
`tests/venv/run.sh` (install into a venv whose `lib/aiml` was removed — the
shape the release is unpacked in; every other case there builds the venv with
`aiml venv <dir>`, which creates it, so the gap was invisible).
Until a v1 release carries it, `datacreatures/.github/workflows/build.yml`
does `mkdir -p <venv>/lib/aiml`, marked there as a crutch.

---

## TL;DR

```
$ aiml venv <venv> asset install datacreatures_assets --kontor <url> --version v1
aiml venv: cannot copy the package into <venv>: Success

$ mkdir -p <venv>/lib/aiml
$ aiml venv <venv> asset install datacreatures_assets --kontor <url> --version v1
installed datacreatures_assets v1 (1069 files, sha256:faf4c675…) → <venv>/assets/datacreatures_assets
```

Two separate defects: the install needs a directory the release package does
not ship, and the message it fails with names errno 0.

## 1. The staging path's parent is never created

`src/core/venv.cpp` (v1.0.2.12):

```cpp
fs::path incoming = root / "lib" / "aiml" / (".asset_new." + pid.string());   // 1571
fs::path outgoing = root / "lib" / "aiml" / (".asset_old." + pid.string());   // 1572
fs::remove_all(incoming, ec);                                                 // 1573
fs::copy(stage, incoming, fs::copy_options::recursive, ec);                   // 1574
cleanup();
if (ec) { … return fail("cannot copy the package into " + root.string() + ": " + ec.message()); }
fs::create_directories(assetDir(root), ec);                                   // 1577
```

Line 1577 creates `<venv>/assets` — but nothing creates `<venv>/lib/aiml`, and
the copy on line 1574 writes into it.

It works for a venv that `aiml venv <dir>` created, because that path does make
the directory (`venv.cpp:2348`, `fs::create_directories(root / "lib" / "aiml")`).
It does **not** work for a venv unpacked from the release tarball: that archive
holds `lib/aiml.version`, `lib/aiml-builtin/` and `lib/wasm32/`, and no
`lib/aiml/`. Checked against the published
`generic/aiml/v1.0.2.12/aiml-x86_64-linux.tar.gz`:

```
$ tar -tzf aiml-x86_64-linux.tar.gz | grep '^lib/aiml'
lib/aiml.version
lib/aiml-builtin/
lib/aiml-builtin/ui_test/…
```

Other code paths depend on the same directory and so have the same exposure:
`aiml.packages.json` (546), `aiml.installed.json` (547), `lib/aiml/<name>` for
tool installs (1055), `aiml.assets.json` (1260) and `aiml.release.json` (1666).

`writeText` (116) does not create the parent either, so on a release venv the
record write would have failed next, right after the copy — the one `mkdir -p`
hid both.

**Fix**: create the directory where it is needed, not in the package.
`tools/ci/package_release.sh` ships `bin/aiml`, `lib/libaiml.so`,
`lib/aiml.version`, `lib/aiml-builtin/`, `lib/wasm32/` and the bundled `.so`
files — release content. `lib/aiml/` holds the records of *one venv*
(`aiml.packages.json`, `aiml.installed.json`, `aiml.assets.json`,
`aiml.release.json`), which have no business in a release. An earlier draft of
this finding offered shipping the directory as an alternative; that was wrong.

## 2. The failure message says `Success`

`ec.message()` prints `Success`, i.e. errno 0, while `if (ec)` took the branch.
A message that claims success for a failure is worse than none: it sent me
after two wrong causes (a cross-device rename, then `$AIML_CACHE` on another
filesystem) before the source made it obvious. `/tmp` and `$HOME` were on the
same filesystem the whole time.

I did not establish the mechanism — a plausible reading is that `ec` is left
over from an earlier call (1551 `create_directories(stage, ec)`, 1573
`remove_all`) and the failing `fs::copy` does not overwrite it, so the branch
is taken on a stale value whose message no longer fits. Worth confirming before
fixing, because the right fix differs: clearing `ec` before each call, versus
reporting the real error.

## Reproducing

```
curl … -o aiml.tar.gz <kontor>/generic/aiml/v1.0.2.12/aiml-x86_64-linux.tar.gz
mkdir venv && tar -xzf aiml.tar.gz -C venv
KONTOR_TOKEN=… venv/bin/aiml venv venv asset install <name> --kontor <url> --version <v>
#   → aiml venv: cannot copy the package into venv: Success
mkdir -p venv/lib/aiml      # and the same call succeeds
```

Suggested regression test for `tests/venv/run.sh`: build the venv the way the
release is consumed — unpack the packaged tarball rather than calling
`aiml venv <dir>` — then `asset install` into it. The present tests pass
because they create the venv with the command, which makes `lib/aiml`.
