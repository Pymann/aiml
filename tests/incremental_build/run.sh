#!/usr/bin/env bash
# SPEC: 68_venv
# run.sh — F68-197: `aiml build` compiles an .aiml source again exactly when something that
# went into its objects is different: the source, an import at any depth (also a file older
# than before), an option, a define, a compiler switch of the environment, the compiler, an
# asset, the package table — and never links an object of an import that is gone.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
export AIML
unset AIML_JOBS AIML_PACKAGES
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()    { echo "  ok   $1"; }
bad()   { echo "  FAIL $1"; sed 's/^/       /' "$WORK/log" | cut -c1-200 | tail -6; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

P="$WORK/my project"; mkdir -p "$P/lib" "$P/img"; cd "$P"
unit() {  # unit <function> <number> [<import>]
  [ -z "${3:-}" ] || printf -- '- import: "%s"\n\n' "$3"
  printf -- '- def:\n    name: %s\n    args: []\n    return: i32\n    body:\n      - return: %s\n' "$1" "$2"
}
entry() {  # entry <number> <import>: a program of three files wants a main and a class
  unit top_a "$1" "$2"
  printf -- '\n- def:\n    name: main\n    args: []\n    return: i32\n    body:\n      - decl: [part, Part, { new: Part }]\n      - return: 0\n'
}
low() {
  printf -- '- class:\n    name: Part\n    methods:\n      - def:\n          name: value\n          args: []\n          return: i32\n          body:\n            - return: 1\n\n'
  unit low "$1"
}
low 1 > lib/low.aiml
unit mid 2 "lib/low.aiml" > lib/mid.aiml
unit other 3 > lib/other.aiml
entry 4 "lib/mid.aiml" > a.aiml
unit top_b 5 "lib/other.aiml" > b.aiml
cp "$AIML" "$WORK/aimlc" 2>/dev/null
config() {  # config [<more fields>]
  cat > exodus.json <<EOT
{ "\$schema": "exodus.project.config-1.0", "name": "inc", "version": "1.0", "source_root": ".",
  "output_type": "static_lib", "sources": ["a.aiml", "b.aiml"],
  "compiler": { "name": "$WORK/aimlc" }, "linker": { "name": "ar" }${1:-} }
EOT
}
config
# build <option>...: what was compiled, as "a b", ends up in $made; $rc is the exit code.
build() {
  "$AIML" build "$@" > "$WORK/log" 2>&1; rc=$?
  made=$(grep -oE '^  \$ .*/(a|b)\.aiml -o' "$WORK/log" | sed -E 's/.*\/(a|b)\.aiml -o/\1/' | sort | tr '\n' ' ')
  made="${made% }"
}
# expect <name> <what was compiled> [<option>...]: and a build after it compiles nothing.
expect() {
  local name="$1" want="$2"; shift 2
  build "$@"
  local first="$made" frc=$rc
  build "$@"
  check "$name" '[ $frc = 0 ] && [ "$first" = "$want" ] && [ $rc = 0 ] && [ -z "$made" ]'
}
linked() { grep -q '^  \$ ar ' "$WORK/log"; }
members() { ar t out/inc/libinc.a | sort | tr '\n' ' '; }

expect "the first build compiles both"               "a b"
check  "… and says so of the second, link included"  '[ "$(grep -c "is up to date" "$WORK/log")" = 3 ] && ! linked'
check  "the archive holds sources and imports"       '[ "$(members)" = "a.o b.o lib_low_aiml.o lib_mid_aiml.o lib_other_aiml.o " ]'
entry 40 "lib/mid.aiml" > a.aiml
expect "a changed source: only it"                   "a"
low 10 > lib/low.aiml
expect "an import of an import"                      "a"
touch -d '2001-01-01' lib/other.aiml
expect "an import that is older than before"         "b"
expect "-O2"                                         "a b" -O2
expect "back to no -O"                               "a b"
config ', "defines": { "LEVEL": 3 }'
expect "a define"                                    "a b"
config; build
config ', "output_type_note": "x"'
expect "a changed configuration, as in exodus"       "a b"
export AIML_MODEL_REFCOUNT=0
expect "a compiler switch in the environment"        "a b"
unset AIML_MODEL_REFCOUNT; build
touch -d '2001-01-01' "$WORK/aimlc"
expect "another compiler, also an older one"         "a b"
config ', "asset_directories": ["img"]'
expect "an asset directory"                          "a b"
echo x > img/note.txt
expect "a new asset"                                 "a b"
config; build
echo '{ "packages": {} }' > aiml.packages.json
expect "a package table that was not there"          "a b"
rm out/inc/lib_low_aiml.o
expect "a missing object of an import"               "a"

echo "what must not stay:"
entry 41 "lib/low.aiml" > a.aiml
expect "an import less"                              "a"
check  "… its object is not in the archive"          '[ "$(members)" = "a.o b.o lib_low_aiml.o lib_other_aiml.o " ]'
touch out/inc/stale_aiml.o; build
check  "a foreign object is removed"                 '[ $rc = 0 ] && [ ! -e out/inc/stale_aiml.o ]'
cp -p lib/low.aiml "$WORK/low"; echo '- nope: [' >> lib/low.aiml
build
check  "a broken import fails the build"             '[ $rc != 0 ] && [ "$made" = "a" ] && [ ! -e out/inc/libinc.a ]'
build
check  "… and the next one, compiling only that"     '[ $rc != 0 ] && [ "$made" = "a" ]'
cp -p "$WORK/low" lib/low.aiml
expect "the old file put back: compiled again"       "a"
rm lib/other.aiml
build
check  "an import that is gone fails the build"      '[ $rc != 0 ] && [ "$made" = "b" ]'
unit other 3 > lib/other.aiml; build

echo "the link:"
build; check "nothing changed: no link"              '[ $rc = 0 ] && ! linked && [ -f out/inc/libinc.a ]'
echo x >> out/inc/libinc.a
build; check "a changed artifact is linked again"    '[ $rc = 0 ] && linked && [ -z "$made" ] && ar t out/inc/libinc.a >/dev/null'
rm out/inc/libinc.a
build; check "a missing one too"                     '[ $rc = 0 ] && linked && [ -z "$made" ] && [ -f out/inc/libinc.a ]'
mkdir -p hooks; printf -- '- print: "after the link"\n' > hooks/after.aiml
config ', "post_linkage": "hooks/after.aiml"'; build
build; check "with a post_linkage hook always"       '[ $rc = 0 ] && linked && [ -z "$made" ] && grep -q "after the link" "$WORK/log"'
config; build

echo "same result as a clean build:"
( cd out/inc; for o in *.o; do cksum "$o"; done ) > "$WORK/sums"
build --clean
check  "every object"                                '[ $rc = 0 ] && [ "$made" = "a b" ] && ( cd out/inc; for o in *.o; do cksum "$o"; done ) | cmp - "$WORK/sums"'

echo "as exodus (F68-112, F68-199):"
cp a.aiml keep_a; cp b.aiml keep_b
echo '- nope: [' > a.aiml; unit top_b 50 "lib/other.aiml" > b.aiml
build -j 1
check  "a failure does not stop the other compile"   '[ $rc = 1 ] && [ "$made" = "a b" ] && [ -f out/inc/b.o ]'
echo '- nope: [' > b.aiml
build -j 1
check  "every failed source is named"                'grep -q "compiling a.aiml failed" "$WORK/log" && grep -q "compiling b.aiml failed" "$WORK/log"'
cp keep_a a.aiml; cp keep_b b.aiml
printf '#!/bin/sh\necho "$AIML_JOBS" > "%s/jobs"\nexec "%s" "$@"\n' "$WORK" "$AIML" > "$WORK/tell"; chmod +x "$WORK/tell"
Q="$WORK/all"; mkdir "$Q"; cd "$Q"
unit one 1 > good.aiml; echo '- nope: [' > broken.aiml
part() {  # part <file> <name> <source> <dependencies>
  cat > "$1.json" <<EOT
{ "\$schema": "exodus.project.config-1.0", "name": "$2", "version": "1.0", "output_type": "static_lib",
  "sources": ["$3.aiml"], "dependencies": [$4], "compiler": { "name": "$WORK/tell" }, "linker": { "name": "ar" } }
EOT
}
order() { grep -oE '^building .*json' "$WORK/log" | sed 's/building //; s/.json//' | tr '\n' ' '; }
part a app good '{ "name": "mid" }, { "name": "elsewhere" }'; part b mid good '{ "name": "base" }'
part c base good ''; part d alone good ''
build --all
check  "--all: dependencies first"                   '[ $rc = 0 ] && [ "$(order)" = "c d b a " ]'
check  "without -j and jobs: four"                   '[ "$(cat "$WORK/jobs")" = 4 ]'
part c base broken ''
build --all
check  "--all: a failure, the others are built"      '[ $rc = 1 ] && [ "$(order)" = "c d b a " ] && grep -q "1 of 4 failed: c.json" "$WORK/log"'
part c base good '{ "name": "app" }'
build --all
check  "--all: a circle is refused"                  '[ $rc = 1 ] && [ -z "$(order)" ] && grep -q circle "$WORK/log"'
cd "$P"

if [ "$fail" -eq 0 ]; then echo "incremental_build: PASS"; else echo "incremental_build: FAIL"; fi
exit "$fail"
