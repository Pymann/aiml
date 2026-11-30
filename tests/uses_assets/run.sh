#!/usr/bin/env bash
# SPEC: 74_asset_use
# run.sh — the uses_assets decorator (spec/74 §1-§3a): the parameterised decorator parses
# beside bare names; a folder/manifest that resolves compiles; a missing path, a manifest
# stem with no asset (ALL reported), an unknown kind and a folder empty of the kind each
# fail the build (F74-10); and the decorator does not change behaviour (F74-8).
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

AR="$WORK/assets"; mkdir -p "$AR/cards" "$AR/lists"
cp tests/_asset_fixtures/basic/resources/textures/hammer.png "$AR/cards/"
cp tests/_asset_fixtures/basic/resources/textures/golem.png  "$AR/cards/"
printf 'hammer\ngolem\n'                 > "$AR/lists/deck.list"   # stems exist as texture
printf 'hammer\nmissing_one\nabsent_two\n' > "$AR/lists/bad.list"  # two that do not

# prog <name> <decorator-or-empty> : a program whose one function optionally carries the decorator
prog() {
  local f="$WORK/$1.aiml" dec="$2"
  { echo "- def:"; echo "    name: draw_them"; echo "    args: [[idx, i64]]"; echo "    return: i64"
    [ -n "$dec" ] && echo "    decorator: [$dec]"
    echo "    body:"; echo "      - return: { '+': [idx, 1] }"
    echo "- decl: [out, i64, { call: [draw_them, 41] }]"
    echo "- print: [\"out=\${out}\"]"; echo "- call: [sys.exit, 0]"; } > "$f"
  echo "$f"
}
run() { OUT=$("$AIML" "$1" --asset-roots="$AR" -r 2>&1); RC=$?; }
has() { printf '%s\n' "$OUT" | grep -qF -- "$1"; }

# ── F74-8: behaviour unchanged, and the parameterised decorator parses beside a bare name ──
run "$(prog plainp '')"
PLAIN="$OUT"; [ $RC -eq 0 ] && printf '%s\n' "$OUT" | grep -q 'out=42' || bad "plain program (rc=$RC): $OUT"
run "$(prog withdec '{ uses_assets: [texture, "cards"] }')"
[ $RC -eq 0 ] && [ "$OUT" = "$PLAIN" ] && ok "folder form compiles; behaviour unchanged (F74-3/8)" \
                                       || bad "folder form changed behaviour or failed (rc=$RC): $OUT"
run "$(prog mixdec 'vocab, { uses_assets: [texture, "lists/deck.list"] }')"
[ $RC -eq 0 ] && has 'out=42' && ok "manifest form parses beside a bare decorator and compiles (F74-1/5)" \
                              || bad "mixed decorator list failed (rc=$RC): $OUT"

# ── F74-10: a missing asset fails the build ──
run "$(prog badpath '{ uses_assets: [texture, "no/such/dir"] }')"
[ $RC -ne 0 ] && has "does not exist under any asset root" && ok "a path under no root fails the build (F74-10)" \
                                                           || bad "missing path did not fail (rc=$RC): $OUT"
run "$(prog badman '{ uses_assets: [texture, "lists/bad.list"] }')"
[ $RC -ne 0 ] && has "missing_one" && has "absent_two" \
  && ok "a manifest with missing stems fails and names ALL of them (F74-10)" \
  || bad "manifest missing-stems not all reported (rc=$RC): $OUT"
run "$(prog badkind '{ uses_assets: [sprite, "cards"] }')"
[ $RC -ne 0 ] && has "unknown asset kind" && ok "an unknown kind fails the build (F74-2)" \
                                          || bad "unknown kind did not fail (rc=$RC): $OUT"
run "$(prog emptykind '{ uses_assets: [audio, "cards"] }')"
[ $RC -ne 0 ] && has "holds no audio asset" && ok "a folder with no asset of the kind fails (F74-10)" \
                                            || bad "empty-of-kind folder did not fail (rc=$RC): $OUT"

# ── a bare-only decorator list still works (no regression) ──
run "$(prog bareonly 'vocab')"
[ $RC -eq 0 ] && ok "a bare-name decorator list still parses (spec/55)" || bad "bare decorator regressed (rc=$RC): $OUT"

[ $fail -eq 0 ] && echo "PASS uses_assets" || echo "FAIL uses_assets"
exit $fail
