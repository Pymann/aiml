#!/usr/bin/env bash
# SPEC: 62_pipelines, 29_2_sys_exec
# run.sh — compiling from several threads at once (spec/62 F62-99): mixed.aiml, several
# times, because the errors it looks for depend on timing; under the JIT and as a built
# program, whose threads and libaiml take other paths.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
LIB="${LIBAIML_DIR:-$ROOT/out/libaiml}"
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1 AIML_LINT_GLOBALS=0
fail=0
rounds() {   # rounds <what> <n> <command...>
  local what="$1" n="$2" bad=0 rc; shift 2
  for i in $(seq "$n"); do
    timeout 60 "$@" > "$WORK/out" 2>&1; rc=$?
    if [ $rc -ne 0 ] || ! grep -q "mixed PASS" "$WORK/out"; then
      bad=$((bad + 1)); echo "       run $i: exit code $rc"; grep -E "WRONG|CRASH|libaiml" "$WORK/out" | head -8
    fi
  done
  if [ $bad -eq 0 ]; then echo "  ok   $what: $n of $n runs"; else echo "  FAIL $what: $bad of $n runs"; fail=1; fi
}
SRC=tests/concurrent_exec/mixed.aiml
rounds "JIT" 3 "$AIML" "$SRC"
if "$AIML" "$SRC" -o "$WORK/mixed.o" > "$WORK/log" 2>&1 &&
   g++ -rdynamic -o "$WORK/mixed" "$WORK/mixed.o" -L"$LIB" -laiml -lpthread -ldl -lm -Wl,-rpath,"$LIB" >> "$WORK/log" 2>&1; then
  rounds "built program" 3 "$WORK/mixed"
else
  echo "  FAIL the program does not build"; tail -5 "$WORK/log"; fail=1
fi
[ $fail -eq 0 ] && echo "PASS concurrent_exec" || echo "FAIL concurrent_exec"
exit $fail
