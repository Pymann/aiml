#!/usr/bin/env bash
# SPEC: 72_build_defines
# when_errors.sh — what `when:` refuses (spec/72 F72-12/13): a condition that cannot be decided
# while compiling, and a branch written as a flow list.  Also: a diagnostic in a chosen
# declaration keeps its line number.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()  { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
cat > "$WORK/nonconst.aiml" <<'EOT'
- decl: [runtime_flag, bool, true]
- when:
    condition: runtime_flag
    then:
      - def: { name: main, return: i32, body: [{ return: 0 }] }
EOT
OUT=$("$AIML" "$WORK/nonconst.aiml" 2>&1); RC=$?
[ $RC -ne 0 ] && printf '%s' "$OUT" | grep -q "cannot be decided" && ok "a non-const global cannot decide a when:" || bad "non-const (rc=$RC): $OUT"
cat > "$WORK/flow.aiml" <<'EOT'
- decl: [flag_value, bool, true, { const: true }]
- when: { condition: flag_value, then: [{ def: { name: main, return: i32, body: [{ return: 0 }] } }] }
EOT
OUT=$("$AIML" "$WORK/flow.aiml" 2>&1); RC=$?
[ $RC -ne 0 ] && printf '%s' "$OUT" | grep -q "block list" && ok "a flow list is refused with the fix" || bad "flow (rc=$RC): $OUT"
cat > "$WORK/lines.aiml" <<'EOT'
- decl: [flag_value, bool, true, { const: true }]
- when:
    condition: flag_value
    then:
      - def:
          name: main
          return: i32
          body:
            - return: { call: [no_such_function_here] }
EOT
OUT=$("$AIML" "$WORK/lines.aiml" 2>&1); RC=$?
[ $RC -ne 0 ] && printf '%s' "$OUT" | grep -q "lines.aiml:9" && ok "a chosen declaration keeps its line numbers" || bad "lines (rc=$RC): $OUT"
[ $fail -eq 0 ] && echo "when_errors: PASS" || { echo "when_errors: FAIL"; exit 1; }
