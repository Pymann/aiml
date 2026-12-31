#!/usr/bin/env bash
# SPEC: 70_performance
# run.sh — `-O<n>` (spec/70 §12): without it, and with -O0, the object is byte for byte
# the same (F70-100); a level optimizes the module and its imports and changes no result
# (F70-101, F70-102), not even for a function named like one of the C library's
# (F70-105) or an exception that crosses modules; levels never share a cached import
# (F70-103); `aiml build -O<n>` hands the level to every .aiml compile (F70-104).
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1 AIML_LINT_GLOBALS=0
fail=0
ok()    { echo "  ok   $1"; }
bad()   { echo "  FAIL $1"; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

P="$WORK/p"; mkdir -p "$P/lib"; cd "$P"
cat > lib/dep.aiml <<'EOT'
- def:
    name: cos
    args: [[num, f64]]
    return: f64
    body:
      - return: { '+': [num, 100.0] }

- def:
    name: must_be_positive
    args: [[num, i64]]
    return: i64
    body:
      - if:
          condition: { lt: [num, 0] }
          then:
            - throw: { new: [Exception, "negative"] }
      - return: num
EOT
cat > main.aiml <<'EOT'
- import: "lib/dep.aiml"

- def:
    name: pow
    args: [[base, f64], [expo, f64]]
    return: f64
    body:
      - return: { '+': [base, expo] }

- def:
    name: sum_to
    args: [[limit, i64]]
    return: i64
    body:
      - decl: [total, i64, 0]
      - decl: [idx, i64, 0]
      - while:
          condition: { lt: [idx, limit] }
          body:
            - set: [total, { '+': [total, { '*': [idx, idx] }] }]
            - set: [idx, { '+': [idx, 1] }]
      - return: total

- def:
    name: guarded
    args: [[num, i64]]
    return: string
    body:
      - try:
          body:
            - decl: [val, i64, { call: [must_be_positive, num] }]
            - return: "fine ${val}"
          catch:
            - type: Exception
              var: err
              body:
                - return: "caught"
      - return: "never"

- def:
    name: main
    return: i32
    body:
      - decl: [names, list<string>]
      - call: [names.push, "aaa"]
      - call: [names.push, "bbb"]
      - decl: [total, i64, { call: [sum_to, 1000] }]
      - decl: [own_pow, f64, { call: [pow, 2.0, 5.0] }]
      - decl: [own_cos, f64, { call: [cos, 0.0] }]
      - decl: [good, string, { call: [guarded, 4] }]
      - decl: [evil, string, { call: [guarded, -4] }]
      - decl: [count, i64, names.len]
      - print: ["${total} ${own_pow} ${own_cos} ${good} ${evil} ${count}"]
      - return: 3
EOT
WANT="332833500 7 100 fine 4 caught 2"

# ── F70-102: every level gives the program's result (JIT) ────────────────────
for lvl in "" -O0 -O1 -O2 -O3; do
  out=$("$AIML" main.aiml $lvl 2>"$WORK/err"); rc=$?
  check "JIT ${lvl:-without the option}: result and exit code" '[ "$out" = "$WANT" ] && [ $rc -eq 3 ]'
  [ "$out" = "$WANT" ] || { echo "       got '$out' (rc $rc)"; tail -3 "$WORK/err"; }
done

# ── F70-103: two levels are two cached imports ───────────────────────────────
n=$(find "$AIML_CACHE" -name '*dep_aiml__*.o' | wc -l)
check "the import is cached once per level (F70-103), found $n" '[ "$n" -eq 4 ]'

# ── F70-100/101: objects ─────────────────────────────────────────────────────
for d in none O0 O2; do
  mkdir -p "$WORK/$d"
  opt=""; [ $d = none ] || opt="-$d"
  "$AIML" main.aiml $opt -o "$WORK/$d/main.o" >/dev/null 2>&1 || bad "compile $d"
  rm -f "$WORK/$d"/*.d
  check "objects of module and import are there ($d)" '[ -f "$WORK/$d/main.o" ] && [ "$(ls "$WORK/$d"/*.o | wc -l)" -eq 2 ]'
done
check "-O0 writes the objects of a run without the option (F70-100)" 'diff -r "$WORK/none" "$WORK/O0" >/dev/null'
check "-O2 changes the module (F70-101)"  '! cmp -s "$WORK/O0/main.o" "$WORK/O2/main.o"'
dep=$(cd "$WORK/O0" && ls *.o | grep -v '^main\.o$')
check "-O2 changes the import (F70-101)"  '[ -n "$dep" ] && ! cmp -s "$WORK/O0/$dep" "$WORK/O2/$dep"'

"$AIML" main.aiml     -o "$WORK/a.ll" >/dev/null 2>&1
"$AIML" main.aiml -O2 -o "$WORK/b.ll" >/dev/null 2>&1
fn() { awk -v f="@$1(" '/^define/ && index($0, f) {p=1} p {print} p && /^}/ {exit}' "$2"; }
check "text IR: sum_to keeps its variables in memory without -O" 'fn sum_to "$WORK/a.ll" | grep -q alloca'
check "text IR: and in registers with -O2" 'fn sum_to "$WORK/b.ll" | grep -q "^define" && ! fn sum_to "$WORK/b.ll" | grep -q alloca'

# ── The command line ─────────────────────────────────────────────────────────
for bogus in -O -O4 -Os -O22; do
  out=$("$AIML" main.aiml $bogus 2>&1); rc=$?
  check "$bogus is refused by name" '[ $rc -eq 1 ] && echo "$out" | grep -qF -- "not '"'$bogus'"'"'
done
out=$("$AIML" main.aiml -O3 -O0 -o "$WORK/last.o" 2>&1)
check "the last level wins" 'cmp -s "$WORK/last.o" "$WORK/none/main.o"'

# ── F70-104: aiml build ──────────────────────────────────────────────────────
VENV="$WORK/v"
"$AIML" venv create "$VENV" >/dev/null 2>&1 || bad "cannot make a venv"
cat > exodus.json <<'EOT'
{ "$schema": "exodus.project.config-1.0", "name": "opt", "version": "0.1.0",
  "output_type": "executable", "sources": ["main.aiml"],
  "compiler": { "name": "$AIML" },
  "linker": { "name": "g++", "flags": ["-rdynamic"], "libraries": ["aiml", "pthread", "dl"],
              "library_paths": ["$AIML_VENV/lib"] } }
EOT
build() { env AIML_VENV="$VENV" AIML="$VENV/bin/aiml" "$VENV/bin/aiml" build "$@" >"$WORK/build.log" 2>&1; }
exe=out/opt/opt
build;      check "aiml build"     '[ -x $exe ]'; cp $exe "$WORK/plain"
build -O2;  check "aiml build -O2" '[ -x $exe ]'; cp $exe "$WORK/opt"
check "every .aiml compile gets the level (F70-104)" 'grep -q -- "main.aiml.* -O2" "$WORK/build.log"'
build;      cp $exe "$WORK/again"
for e in plain opt; do
  out=$("$WORK/$e" 2>&1); rc=$?
  check "the $e program: result and exit code" '[ "$out" = "$WANT" ] && [ $rc -eq 3 ]'
  [ "$out" = "$WANT" ] || echo "       got '$out' (rc $rc)"
done
check "a build after a switch holds nothing of the other level" \
  '! cmp -s "$WORK/plain" "$WORK/opt" && cmp -s "$WORK/plain" "$WORK/again"'
build -O7;  rc=$?
check "aiml build refuses -O7" '[ $rc -ne 0 ]'

[ $fail -eq 0 ] && echo "PASS optimize" || echo "FAIL optimize"
exit $fail
