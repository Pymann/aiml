#!/usr/bin/env bash
# SPEC: 68_venv
# run.sh — F68-196: with `-j <n>` the imports of a program compile n at a time, each in a
# process of its own.  Objects, depfile, messages and their order are those of `-j 1`; an
# import that fails or whose process dies fails the compile and is named.  `aiml build`
# compiles its .aiml sources at once and gives the rest of its jobs to their imports.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
export AIML
unset AIML_JOBS
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()    { echo "  ok   $1"; }
bad()   { echo "  FAIL $1"; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

P="$WORK/p"; mkdir -p "$P/lib"; cd "$P"
# Eight modules, all of them using the first one; each has an enum with a member nobody
# uses, so that the whole-program check needs the facts of every import.
for m in 0 1 2 3 4 5 6 7; do
  {
    [ "$m" = 0 ] || printf -- '- import: "lib/mod0.aiml"\n\n'
    printf -- '- enum:\n    name: Kind%s\n    values:\n      - unused%s: 1\n\n' "$m" "$m"
    printf -- '- class:\n    name: Part%s\n    methods:\n      - def:\n          name: value\n          args: []\n          return: i32\n          body:\n            - return: %s\n\n' "$m" "$m"
    for i in $(seq 120); do
      printf -- '- def:\n    name: calc%s_%s\n    args: [[num, i32]]\n    return: i32\n    body:\n      - return: { "+": [num, %s] }\n\n' "$m" "$i" "$i"
    done
  } > "lib/mod$m.aiml"
done
main() {  # main <mod>...
  for m in "$@"; do printf -- '- import: "lib/mod%s.aiml"\n' "$m"; done
  printf -- '\n- def:\n    name: main\n    args: []\n    return: i32\n    body:\n'
  printf -- '      - decl: [part, Part%s, { new: Part%s }]\n' "$1" "$1"
  printf -- '      - decl: [res, i32, { call: ["calc%s_5", 10] }]\n      - print: "sum ${res}"\n      - return: 0\n' "$1"
}
main 7 6 5 4 3 2 1 > main.aiml

compile() {  # compile <dir> <source> <option>...
  local dir="$1" src="$2"; shift 2
  rm -rf out; mkdir -p out "$dir"
  "$AIML" "$src" -o out/main.o "$@" > "$dir/stdout" 2> "$dir/stderr"; echo $? > "$dir/rc"
  mv out "$dir/objs"
}
echo "imports:"
compile "$WORK/one" main.aiml -j 1
compile "$WORK/four" main.aiml -j 4
compile "$WORK/none" main.aiml
AIML_JOBS=4 compile "$WORK/env" main.aiml
check "the program compiles"                       '[ "$(cat "$WORK/one/rc")" = 0 ]'
check "eight imports and the main object"          '[ "$(ls "$WORK/four/objs"/*.o | wc -l)" = 9 ]'
check "-j 4: the same objects, depfile, messages"  'diff -r "$WORK/one" "$WORK/four"'
check "AIML_JOBS=4: the same"                      'diff -r "$WORK/one" "$WORK/env"'
check "without -j: the same"                       'diff -r "$WORK/one" "$WORK/none"'
check "whole-program checks see every import"      'cat "$WORK/four/stdout" "$WORK/four/stderr" | grep -q "Kind7.unused7"'
compile "$WORK/o1" main.aiml -j 1 -O2
compile "$WORK/o4" main.aiml -j 4 -O2
check "-O2 -j 4: the same as -O2 -j 1"             'diff -r "$WORK/o1" "$WORK/o4"'

# How many processes there are, seen from outside.
"$AIML" main.aiml -o "$WORK/seen.o" -j 3 > /dev/null 2>&1 &
pid=$!; most=0
while kill -0 "$pid" 2>/dev/null; do
  now=$(cat "/proc/$pid/task/$pid/children" 2>/dev/null | wc -w)
  [ "$now" -gt "$most" ] && most=$now
done
wait "$pid"
check "-j 3: three at once, never more ($most)"    '[ "$most" = 3 ]'

echo "failures:"
cp lib/mod3.aiml keep3; cp lib/mod5.aiml keep5
for m in 3 5; do
  printf -- '- def:\n    name: wrong%s\n    args: []\n    return: i32\n    body:\n      - return: { call: ["no_such_function%s"] }\n' "$m" "$m" >> "lib/mod$m.aiml"
done
compile "$WORK/bad1" main.aiml -j 1
compile "$WORK/bad4" main.aiml -j 4
check "an import with an error fails the compile"  '[ "$(cat "$WORK/bad4/rc")" = 1 ]'
check "both are reported"                          'grep -q no_such_function3 "$WORK/bad4/stderr" && grep -q no_such_function5 "$WORK/bad4/stderr"'
check "as with -j 1, in the same order"            'diff -r "$WORK/bad1" "$WORK/bad4"'
cp keep3 lib/mod3.aiml; cp keep5 lib/mod5.aiml
check "-j 0 and -j x are refused"                  '! "$AIML" main.aiml -o "$WORK/x.o" -j 0 2>/dev/null && ! "$AIML" main.aiml -o "$WORK/x.o" -j x 2>/dev/null'

# The first child process of a compile is killed.
"$AIML" main.aiml -o "$WORK/killed.o" -j 2 > "$WORK/killed" 2>&1 &
pid=$!; child=""
while kill -0 "$pid" 2>/dev/null && [ -z "$child" ]; do
  child=$(cut -d' ' -f1 "/proc/$pid/task/$pid/children" 2>/dev/null)
done
[ -n "$child" ] && kill -9 "$child" 2>/dev/null
wait "$pid"; rc=$?
check "an import whose process dies fails it too"  '[ "$rc" = 1 ] && grep -q "was not compiled: its process was ended by signal 9" "$WORK/killed"'

echo "aiml build:"
main 1 2 3 > part_a.aiml; main 4 5 6 > part_b.aiml
cat > "$WORK/aimlc" <<EOT
#!/usr/bin/env bash
# The compiler, and a line per compile: the jobs it was given.
echo "\$AIML_JOBS" >> "$WORK/given"
exec "$AIML" "\$@"
EOT
chmod +x "$WORK/aimlc"
config() {  # config <name> <sources>
  cat > "$1.json" <<EOT
{ "\$schema": "exodus.project.config-1.0", "name": "$1", "version": "1.0", "source_root": ".",
  "output_type": "static_lib", "sources": [$2],
  "compiler": { "name": "$WORK/aimlc" }, "linker": { "name": "ar" } }
EOT
}
config two '"part_a.aiml", "part_b.aiml"'; config single '"main.aiml"'
build() { : > "$WORK/given"; "$AIML" build --clean -c "$1.json" -j "$2" > "$WORK/log" 2>&1; }
check "two sources, -j 4"                          'build two 4'
check "… two jobs each"                            '[ "$(tr "\n" " " < "$WORK/given")" = "2 2 " ]'
cp -r out/two "$WORK/two4"
check "two sources, -j 1"                          'build two 1'
check "… one job each"                             '[ "$(tr "\n" " " < "$WORK/given")" = "1 1 " ]'
check "the same archive"                           '( for o in $(cd out/two; find . -name "*.o"); do cmp "out/two/$o" "$WORK/two4/$o" || exit 1; done )'
check "one source gets all jobs"                   'build single 4 && [ "$(cat "$WORK/given")" = 4 ]'
echo '- nope: [' > part_b.aiml
build two 4; rc=$?
check "a source that fails is named"               '[ "$rc" != 0 ] && grep -q "compiling part_b.aiml failed" "$WORK/log"'

if [ "$fail" -eq 0 ]; then echo "parallel_build: PASS"; else echo "parallel_build: FAIL"; fi
exit "$fail"
