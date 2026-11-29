#!/usr/bin/env bash
# SPEC: 72_build_defines
# run.sh — defines on the compiler's command line (spec/72 §1, §3): the licence example in both
# variants, override of a declared global, the types of F72-5, the errors of F72-2/4/6/7, the
# warning of F72-8 and the object cache of F72-9.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1
fail=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
# run <dir> <args...> → sets OUT (stdout+stderr) and RC
run() { local d="$1"; shift; OUT=$(cd "$d" && "$AIML" "$@" 2>&1); RC=$?; }
has() { printf '%s\n' "$OUT" | grep -qF -- "$1"; }

# ── §3: the licence check ─────────────────────────────────────────────────
L="$WORK/lic"; mkdir -p "$L/lic"
cat > "$L/app.aiml" <<'EOT'
- when:
    condition: license_check
    then:
      - import: "lic/license.aiml"

- def:
    name: main
    return: i32
    body:
      - if:
          condition: license_check
          then:
            - if:
                condition: { neq: [{ call: [license_verify] }, 0] }
                then: [{ print: ["no valid licence"] }, { return: 3 }]
      - print: ["running"]
      - return: 0
EOT
cat > "$L/lic/license.aiml" <<'EOT'
- def:
    name: license_verify
    return: i32
    body:
      - return: 1
EOT
run "$L" app.aiml --define license_check=true
[ $RC -eq 3 ] && has "no valid licence" && ok "licensed variant runs the check" || bad "licensed variant (rc=$RC): $OUT"
mv "$L/lic" "$L/lic.away"
run "$L" app.aiml --define license_check=false
[ $RC -eq 0 ] && has "running" && ok "the variant without the check needs no licence file" || bad "free variant (rc=$RC): $OUT"
run "$L" app.aiml --define license_check=false -o "$L/free.o"
if [ $RC -eq 0 ] && ! nm "$L"/*.o 2>/dev/null | grep -q license_verify; then ok "and contains no licence code"
else bad "free object contains license_verify or did not build (rc=$RC)"; fi
run "$L" app.aiml --define license_check=true
[ $RC -ne 0 ] && ok "the licensed variant does read the import" || bad "licensed variant without lic/ built"
run "$L" app.aiml
[ $RC -ne 0 ] && has "(no global, no define)" && ok "no define, no global: the usual error says so" || bad "missing define (rc=$RC): $OUT"
mv "$L/lic.away" "$L/lic"

# ── F72-4: a define overrides a declared global ───────────────────────────
O="$WORK/over"; mkdir -p "$O"
cat > "$O/ed.aiml" <<'EOT'
- decl: [edition, string, "free"]
- def:
    name: main
    return: i32
    body:
      - print: ["edition=${edition}"]
      - return: 0
EOT
run "$O" ed.aiml
has "edition=free" && ok "without a define the declaration holds" || bad "declared default: $OUT"
run "$O" ed.aiml --define 'edition="pro"'
has "edition=pro" && ok "a define replaces the declared value" || bad "override: $OUT"
run "$O" ed.aiml --define edition=5
[ $RC -ne 0 ] && has "define 'edition'" && ok "a value of the wrong type is an error naming the define" || bad "type mismatch (rc=$RC): $OUT"
cat > "$O/setter.aiml" <<'EOT'
- decl: [tier_name, string, "basic"]
- def:
    name: main
    return: i32
    body:
      - set: [tier_name, "changed"]
      - print: ["tier=${tier_name}"]
      - return: 0
EOT
run "$O" setter.aiml
has "tier=changed" && ok "without a define the global stays writable" || bad "plain global: $OUT"
run "$O" setter.aiml --define 'tier_name="gold"'
[ $RC -ne 0 ] && has "const" && ok "set: on a define is an error (F72-7)" || bad "set on define (rc=$RC): $OUT"
cat > "$O/narrow.aiml" <<'EOT'
- decl: [small_num, i16, 1]
- def:
    name: main
    return: i32
    body:
      - print: ["n=${small_num}"]
      - return: 0
EOT
run "$O" narrow.aiml --define small_num=70000
[ $RC -ne 0 ] && has "define 'small_num'" && ok "an out-of-range value for the declared type is an error" || bad "range (rc=$RC): $OUT"
run "$O" narrow.aiml --define small_num=100
has "n=100" && ok "a value in range takes the declared type" || bad "in range: $OUT"

# ── F72-5: types of a define without a declaration ────────────────────────
T="$WORK/types"; mkdir -p "$T"
cat > "$T/ty.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body:
      - decl: [first_tag, string, { at: [tags, 0] }]
      - decl: [cpu_limit, i64, { call: [limits.get, "cpu"] }]
      - print: ["count=${count} ratio=${ratio} tags=${tags.len} ${first_tag} cpu=${cpu_limit} on=${enabled}"]
      - return: 0
EOT
run "$T" ty.aiml --define count=3 --define ratio=0.5 --define 'tags=["aa","bb"]' \
    --define 'limits={"cpu":4}' --define enabled=true
has "count=3 ratio=0.5 tags=2 aa cpu=4 on=true" && ok "bool, i64, f64, list<string>, map<string:i64>" || bad "types: $OUT"
run "$T" ty.aiml --define count=null --define ratio=0.5 --define 'tags=["aa"]' --define 'limits={"cpu":4}' --define enabled=true
[ $RC -ne 0 ] && has "null" && ok "null is an error" || bad "null (rc=$RC): $OUT"
run "$T" ty.aiml --define cn=3
[ $RC -ne 0 ] && has "cn" && ok "a name shorter than three characters is an error" || bad "short name (rc=$RC): $OUT"
run "$T" ty.aiml --define 'tags=["aa",1]' --define count=3 --define ratio=0.5 --define 'limits={"cpu":4}' --define enabled=true
[ $RC -ne 0 ] && has "define 'tags'" && ok "mixed kinds without a declaration are an error" || bad "mixed (rc=$RC): $OUT"

# ── F72-8: a define no file names ─────────────────────────────────────────
run "$O" ed.aiml --define licence_chek=true
has "define 'licence_chek' is read by no file" && has "edition=free" && ok "an unread define is reported, the build goes on" || bad "unused warning: $OUT"

# ── F72-9: the object cache knows the defines ─────────────────────────────
C="$WORK/cache_proj"; mkdir -p "$C"
cat > "$C/tierlib.aiml" <<'EOT'
- def:
    name: tier_value
    return: i64
    body:
      - return: tier
EOT
cat > "$C/main.aiml" <<'EOT'
- import: "tierlib.aiml"
- def:
    name: main
    return: i32
    body:
      - decl: [got, i64, { call: [tier_value] }]
      - print: ["tier=${got}"]
      - return: 0
EOT
run "$C" main.aiml --define tier=1
has "tier=1" && ok "first variant" || bad "cache first: $OUT"
run "$C" main.aiml --define tier=2
has "tier=2" && ok "the second variant is not served the first one's object" || bad "cache stale: $OUT"
run "$C" main.aiml --define tier=1
has "tier=1" && ok "and the first comes back from the cache" || bad "cache back: $OUT"

# ── F72-12/13: what when: refuses ─────────────────────────────────────────
bash "$ROOT/tests/defines/when_errors.sh" || fail=1

[ $fail -eq 0 ] && echo "defines: PASS" || { echo "defines: FAIL"; exit 1; }
