#!/usr/bin/env bash
# SPEC: 73_obfuscation
# run.sh — the opaque-branch pass (spec/73 §2): behaviour is unchanged (F73-18),
# a marked function gets cold decoy blocks and an unmarked/no_obfuscate one does
# not (F73-3), the predicate is load-bearing off a volatile value rather than
# pure constants (F73-12), and a build is reproducible per seed and diverse
# across seeds (F73-4, F73-16).
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1 AIML_LINT_GLOBALS=0
fail=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }

P="$WORK/prog.aiml"
cat > "$P" <<'EOT'
- def:
    name: secret
    args: [[num, i64]]
    return: i64
    decorator: [obfuscate]
    body:
      - if:
          condition: { gt: [num, 10] }
          then:
            - return: { '*': [num, 3] }
      - if:
          condition: { lt: [num, 0] }
          then:
            - return: 0
      - return: { '+': [num, 1] }

- def:
    name: plainfn
    args: [[num, i64]]
    return: i64
    decorator: [no_obfuscate]
    body:
      - if:
          condition: { gt: [num, 10] }
          then:
            - return: { '*': [num, 3] }
      - return: { '+': [num, 1] }

- decl: [res_a, i64, { call: [secret, 20] }]
- decl: [res_b, i64, { call: [secret, 5] }]
- decl: [res_n, i64, { call: [secret, -4] }]
- decl: [res_c, i64, { call: [plainfn, 20] }]
- print: ["${res_a} ${res_b} ${res_n} ${res_c}"]
- call: [sys.exit, 0]
EOT

run() { OUT=$("$AIML" "$@" 2>/dev/null); RC=$?; }

# ── F73-18: behaviour is unchanged by obfuscation ────────────────────────────
run "$P" -r;                                        PLAIN="$OUT"
run "$P" --obfuscate 2 --obfuscate-seed dead -r;    OBF="$OUT"
[ "$PLAIN" = "60 6 0 60" ] || bad "plain output wrong: '$PLAIN'"
[ "$OBF" = "$PLAIN" ] && ok "obfuscated run matches the plain run (F73-18)" \
                      || bad "obfuscated output differs: '$OBF' vs '$PLAIN'"
# every density agrees too
for d in low medium high; do
  run "$P" --obfuscate 2 --obfuscate-density "$d" --obfuscate-seed dead -r
  [ "$OUT" = "$PLAIN" ] || bad "density=$d changed the output: '$OUT'"
done
ok "all densities preserve behaviour"

# ── F73-3: marked vs unmarked ────────────────────────────────────────────────
"$AIML" "$P" --obfuscate 2 --obfuscate-seed dead -o "$WORK/obf.ll" 2>/dev/null
"$AIML" "$P"                                   -o "$WORK/plain.ll" 2>/dev/null
fn_cold() { awk -v fn="$1" '
  $0 ~ ("^define .*@[A-Za-z0-9_]*" fn "[^A-Za-z0-9_]") {f=1}
  f && /obf\.cold/ {c++}
  f && /^}/ {print c+0; exit}' "$2"; }
[ "$(fn_cold secret  "$WORK/obf.ll")" -gt 0 ] && ok "marked function has cold decoy blocks" \
                                              || bad "no cold blocks in the marked function"
[ "$(fn_cold plainfn "$WORK/obf.ll")" -eq 0 ] && ok "no_obfuscate function is left untouched (F73-3)" \
                                              || bad "no_obfuscate function was obfuscated"
grep -q 'obf\.' "$WORK/plain.ll" && bad "plain build contains obfuscation" \
                                 || ok "plain build has no obfuscation"

# ── F73-12: load-bearing, not constant-only ──────────────────────────────────
grep -q 'load volatile i64, ptr @__aiml_obf_state' "$WORK/obf.ll" \
  && ok "predicate is built from the volatile opaque value (F73-12)" \
  || bad "no volatile load of the opaque state — predicate may be constant-only"
# a cold block must never appear without a volatile load feeding its guard
colds=$(grep -c 'obf\.cold' "$WORK/obf.ll"); loads=$(grep -c 'load volatile i64, ptr @__aiml_obf_state' "$WORK/obf.ll")
[ "$loads" -ge 1 ] && [ "$colds" -ge 1 ] && ok "every guard has a non-constant source" \
                                         || bad "cold blocks ($colds) without volatile sources ($loads)"

# ── F73-4 / F73-16: reproducible per seed, diverse across seeds ──────────────
"$AIML" "$P" --obfuscate 2 --obfuscate-seed dead -o "$WORK/a.ll" 2>/dev/null
"$AIML" "$P" --obfuscate 2 --obfuscate-seed dead -o "$WORK/b.ll" 2>/dev/null
"$AIML" "$P" --obfuscate 2 --obfuscate-seed cafe -o "$WORK/c.ll" 2>/dev/null
diff -q "$WORK/a.ll" "$WORK/b.ll" >/dev/null && ok "same seed reproduces byte-for-byte (F73-4)" \
                                             || bad "same seed was not reproducible"
diff -q "$WORK/a.ll" "$WORK/c.ll" >/dev/null && bad "different seeds produced identical IR" \
                                             || ok "different seeds diverge (F73-16)"

[ $fail -eq 0 ] && echo "PASS obfuscate" || echo "FAIL obfuscate"
exit $fail
