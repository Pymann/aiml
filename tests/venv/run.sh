#!/usr/bin/env bash
# run.sh — aiml environments (spec/68): `aiml venv create <dir>`, the layout, `env`, the RUNPATHs, the
# venv's package table, and the venv as something that is moved around (a layer).
set -uo pipefail
cd "$(dirname "$0")/../.."
# Every verb but `create` works on the ACTIVE venv (F68-3): the caller's must not leak in.
unset AIML_VENV
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()   { echo "  ok   $1"; }
bad()  { echo "  FAIL $1"; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
runpath() { readelf -d "$1" 2>/dev/null | sed -n 's/.*(RUNPATH).*\[\(.*\)\]/\1/p'; }

VENV="$WORK/v"
echo "── aiml venv (spec/68) ──"
out=$("$AIML" venv create "$VENV" 2>&1); rc=$?
check "creates the venv from the build tree (F68-10/11)" '[ $rc -eq 0 ]'
[ $rc -eq 0 ] || echo "$out" | head -5
check "layout: bin/aiml, lib/libaiml.so, lib/aiml/aiml.packages.json, env (F68-1)" \
  '[ -x "$VENV/bin/aiml" ] && [ -f "$VENV/lib/libaiml.so" ] && [ -f "$VENV/lib/aiml/aiml.packages.json" ] && [ -f "$VENV/env" ]'
check "the copies are the build's compiler and runtime" \
  'cmp -s "$AIML" "$VENV/bin/aiml" && cmp -s "$(dirname "$AIML")/../libaiml/libaiml.so" "$VENV/lib/libaiml.so"'
check "no temp files left behind (F68-12)" '[ -z "$(find "$VENV" -name "*.tmp.*")" ]'
check "bin/aiml: RUNPATH starts with \$ORIGIN/../lib (F68-1)" '[[ "$(runpath "$VENV/bin/aiml")" == "\$ORIGIN/../lib"* ]]'
check "lib/libaiml.so: RUNPATH starts with \$ORIGIN (F68-1)" '[[ "$(runpath "$VENV/lib/libaiml.so")" == "\$ORIGIN"* ]]'
check "empty package table" 'grep -q "\"packages\"" "$VENV/lib/aiml/aiml.packages.json"'
check "create makes no cache yet (F68-2)" '[ -z "$(find "$VENV" -name "__aiml_cache")" ]'

echo "── env (F68-20/21) ──"
check "first line is the venv marker" 'head -1 "$VENV/env" | grep -q "^# aiml venv"'
envout=$(env -i PATH=/usr/bin:/bin sh -c ". '$VENV/env'; echo \"\$AIML_VENV|\$AIML|\$(command -v aiml)|\$PATH\"")
check "sets AIML_VENV, AIML and PATH; aiml on PATH is the venv's" \
  '[ "$envout" = "$VENV|$VENV/bin/aiml|$VENV/bin/aiml|$VENV/bin:/usr/bin:/bin" ]'
check "sets nothing else (no LIBRARY_PATH / LD_LIBRARY_PATH)" \
  '[ "$(grep -c "^export" "$VENV/env")" = 3 ] && ! grep -q "LIBRARY_PATH" "$VENV/env"'
envempty=$(env -i PATH= /bin/sh -c ". '$VENV/env'; echo \"\$PATH\"")
check "PATH without a trailing ':' when it was empty" '[ "$envempty" = "$VENV/bin" ]'

echo "── only create names a directory; the rest works on the active venv (F68-3) ──"
cd "$WORK"
out=$("$AIML" venv asset list 2>&1); rc=$?
check "no active venv: refused with the fix, and no directory 'asset' made" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "no active venv" && [ ! -e "$WORK/asset" ]'
out=$("$AIML" venv "$WORK/neu" 2>&1); rc=$?
check "the old form \`aiml venv <dir>\` is refused and names create" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "aiml venv create" && [ ! -e "$WORK/neu" ]'
"$AIML" venv create > /dev/null 2>&1; rc=$?
check "create without a directory is refused" '[ $rc -ne 0 ]'
out=$(AIML_VENV="$WORK/nirgends" "$AIML" venv list 2>&1); rc=$?
check "an AIML_VENV that is no venv is refused" '[ $rc -ne 0 ] && echo "$out" | grep -q "is not a venv"'
out=$(AIML_VENV="$VENV" "$AIML" venv list 2>&1); rc=$?
check "AIML_VENV names the venv a verb works on" '[ $rc -eq 0 ]'
out=$("$VENV/bin/aiml" venv asset list 2>&1); rc=$?
check "without AIML_VENV, a venv's own aiml works on its venv" '[ $rc -eq 0 ]'
out=$(AIML_VENV="$VENV" "$AIML" venv list --runtime x.so 2>&1); rc=$?
check "--runtime belongs to create only" '[ $rc -ne 0 ]'
cd "$ROOT"

# A project that uses a package; the table lookup must find none of its own (it lives in /tmp).
PROJ="$WORK/proj"; mkdir -p "$PROJ"
cp tests/packages/main_file.aiml "$PROJ/"
mkdir -p "$VENV/lib/aiml/demo"; cp -r tests/packages/demo_pkg/. "$VENV/lib/aiml/demo/"
printf '{"packages": {"demo": {"path": "demo", "version": "1.0.0"}}}\n' > "$VENV/lib/aiml/aiml.packages.json"
inproj() { (cd "$PROJ" && env -i HOME="$WORK" AIML_MEM_V3=1 AIML_CACHE="$WORK/cache" sh -c ". '$VENV/env'; $1" 2>&1); }

echo "── packages of the venv (F68-30/31/32) ──"
out=$(inproj "aiml main_file.aiml"); rc=$?
check "JIT run via PATH imports @demo from the venv's table" '[ $rc -eq 0 ] && echo "$out" | grep -q "PASS package import from a file"'
[ $rc -eq 0 ] || echo "$out" | grep -E "ERROR|FAIL" | head -3
check "the venv's aiml keeps its object cache in the venv, and only there (F68-2)" \
  '[ -d "$VENV/__aiml_cache" ] && [ ! -e "$WORK/cache" ] && [ ! -e "$PROJ/__aiml_cache" ]'
mkdir -p "$PROJ/mine/demo"; cp -r tests/packages/demo_pkg/. "$PROJ/mine/demo/"
sed -i 's/demo greets/project greets/' "$PROJ/mine/demo/lib/greet.aiml"
printf '{"packages": {"demo": {"path": "mine/demo", "version": "2.0.0"}}}\n' > "$PROJ/aiml.packages.json"
out=$(inproj "aiml main_file.aiml"); rc=$?
check "the project's own table wins over the venv's" '[ $rc -eq 0 ] && echo "$out" | grep -q "project greets"'
rm -f "$PROJ/aiml.packages.json"
out=$(cd "$PROJ" && env AIML_MEM_V3=1 AIML_CACHE="$WORK/cache" "$AIML" main_file.aiml 2>&1); rc=$?
check "the build-tree compiler (no venv) does not see it: error names the fix" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "aiml venv install"'
out=$(cd "$PROJ" && env AIML_MEM_V3=1 AIML_CACHE="$WORK/cache" AIML_VENV="$VENV" "$AIML" main_file.aiml 2>&1); rc=$?
check "AIML_VENV does not make a foreign compiler read the venv (F68-31)" '[ $rc -ne 0 ]'

echo "── AOT program against the venv (F68-22) ──"
mkdir -p "$WORK/obj"
out=$(inproj "aiml main_file.aiml -o '$WORK/obj/main.o'"); rc=$?
deps=$(ls "$WORK"/obj/*.o 2>/dev/null | grep -v '/main.o$' | tr '\n' ' ')
if [ $rc -eq 0 ] && g++ -o "$VENV/bin/demo_prog" "$WORK/obj/main.o" $deps -L"$VENV/lib" -laiml \
     '-Wl,-rpath,$ORIGIN/../lib' -lpthread -ldl 2> "$WORK/link.err"; then
  out=$(env -i "$VENV/bin/demo_prog" 2>&1); rc=$?
  check "bin/demo_prog runs without LD_LIBRARY_PATH, from \$ORIGIN/../lib" '[ $rc -eq 0 ] && echo "$out" | grep -q "PASS"'
  check "it loads the venv's libaiml.so" \
    'env -i LD_TRACE_LOADED_OBJECTS=1 "$VENV/bin/demo_prog" | grep -q "libaiml.so => $VENV/bin/../lib/libaiml.so"'
else
  bad "compile/link demo_prog (rc=$rc)"; echo "$out" | head -3; head -3 "$WORK/link.err"
fi

echo "── refusing and updating (F68-13/14) ──"
FOREIGN="$WORK/foreign"; mkdir -p "$FOREIGN"; echo keep > "$FOREIGN/file"
out=$("$AIML" venv create "$FOREIGN" 2>&1); rc=$?
check "a non-empty directory that is no venv is refused, untouched" \
  '[ $rc -ne 0 ] && [ "$(ls "$FOREIGN")" = file ] && echo "$out" | grep -qi "venv"'
mkdir -p "$WORK/it's"
out=$("$AIML" venv create "$WORK/it's/v" 2>&1); rc=$?
check "a path with a single quote is refused (F68-20)" '[ $rc -ne 0 ] && [ ! -e "$WORK/it'"'"'s/v/env" ]'
out=$("$AIML" venv create "$WORK/nort" --runtime "$WORK/missing.so" 2>&1); rc=$?
check "a missing runtime is refused and named" '[ $rc -ne 0 ] && echo "$out" | grep -q -- "--runtime"'
out=$("$VENV/bin/aiml" venv create "$VENV" 2>&1); rc=$?
check "update from inside the venv keeps packages and table" \
  '[ $rc -eq 0 ] && [ -d "$VENV/lib/aiml/demo" ] && grep -q "\"demo\"" "$VENV/lib/aiml/aiml.packages.json" && cmp -s "$AIML" "$VENV/bin/aiml"'
check "a venv-made venv takes its runtime from lib/ (F68-11)" \
  '"$VENV/bin/aiml" venv create "$WORK/v3" >/dev/null 2>&1 && cmp -s "$VENV/lib/libaiml.so" "$WORK/v3/lib/libaiml.so"'
check "no lib/wasm32 without one next to the runtime (F68-94)" '[ ! -e "$WORK/v3/lib/wasm32" ]'
REL="$WORK/release"; mkdir -p "$REL/bin" "$REL/lib/wasm32"
cp "$VENV/bin/aiml" "$REL/bin/aiml"; cp "$VENV/lib/libaiml.so" "$REL/lib/libaiml.so"
printf 'archive' > "$REL/lib/wasm32/libaiml_wasm.a"; printf '6.0.12\n' > "$REL/lib/wasm32/emsdk.version"
out=$("$REL/bin/aiml" venv create "$WORK/vw" 2>&1); rc=$?
check "lib/wasm32 next to the runtime comes along into the venv (F68-94)" \
  '[ $rc -eq 0 ] && cmp -s "$REL/lib/wasm32/libaiml_wasm.a" "$WORK/vw/lib/wasm32/libaiml_wasm.a" && cmp -s "$REL/lib/wasm32/emsdk.version" "$WORK/vw/lib/wasm32/emsdk.version"'

# F68-139: the built-in aiml libraries of a release become @<name> in the venv.
mkdir -p "$REL/lib/aiml-builtin/ui_test"
cp "$ROOT/lib/ui_test/ui_test.aiml" "$REL/lib/aiml-builtin/ui_test/ui_test.aiml"
printf '9.9.9\n' > "$REL/lib/aiml.version"
rm -rf "$WORK/vb"; "$REL/bin/aiml" venv create "$WORK/vb" >/dev/null 2>&1; rc=$?
check "a release's built-in library is placed and entered as @ui_test (F68-139)" \
  '[ $rc -eq 0 ] && cmp -s "$ROOT/lib/ui_test/ui_test.aiml" "$WORK/vb/lib/aiml-builtin/ui_test/ui_test.aiml" && grep -q "\"ui_test\": {\"path\": \"../aiml-builtin/ui_test\", \"version\": \"9.9.9\"}" "$WORK/vb/lib/aiml/aiml.packages.json"'
mkdir -p "$WORK/uiproj"
cat > "$WORK/uiproj/use.aiml" <<'EOT'
- import: "@ui_test/ui_test.aiml"
- def:
    name: frame_noop
    body:
      - return: []
- def:
    name: main
    return: i32
    body:
      - return: 0
EOT
OUTB=$(cd "$WORK/uiproj" && "$WORK/vb/bin/aiml" --check use.aiml 2>&1); rcb=$?
check "a program in that venv imports @ui_test/ui_test.aiml (F68-139)" \
  '[ $rcb -eq 0 ] && ! printf "%s" "$OUTB" | grep -q "^error"'
"$WORK/vb/bin/aiml" venv create "$WORK/vb2" >/dev/null 2>&1
check "a venv made from that venv has it too (F68-139)" \
  '[ -f "$WORK/vb2/lib/aiml-builtin/ui_test/ui_test.aiml" ] && grep -q "aiml-builtin/ui_test" "$WORK/vb2/lib/aiml/aiml.packages.json"'
check "and on to a venv made from that venv (F68-94)" \
  '"$WORK/vw/bin/aiml" venv create "$WORK/vw2" >/dev/null 2>&1 && [ -f "$WORK/vw2/lib/wasm32/libaiml_wasm.a" ]'
mv "$VENV" "$WORK/moved"; MOVED="$WORK/moved"
out=$("$MOVED/bin/aiml" venv create "$MOVED" 2>&1); rc=$?
check "a moved venv rewrites env for its new place" \
  '[ $rc -eq 0 ] && grep -q "AIML_VENV='"'"'$MOVED'"'"'" "$MOVED/env" && ! grep -q "$WORK/v'"'"'" "$MOVED/env"'
out=$(cd "$PROJ" && env -i HOME="$WORK" AIML_MEM_V3=1 AIML_CACHE="$WORK/cache" sh -c ". '$MOVED/env'; aiml main_file.aiml" 2>&1); rc=$?
check "the moved venv still finds its packages (F68-32)" '[ $rc -eq 0 ] && echo "$out" | grep -q PASS'
out=$(env -i "$MOVED/bin/demo_prog" 2>&1); rc=$?
check "and its AOT program still runs (relocatable, F68-1)" '[ $rc -eq 0 ]'

echo "── installing tools (§6) ──"
# F68-2/F68-52: an install fetches and builds in the venv's OWN cache, <venv>/__aiml_cache —
# $AIML_CACHE does not move it, so it is set here to show exactly that.
export AIML_CACHE="$WORK/cache"
# F68-53/§7: an install builds with the venv's own `aiml build`.  exodus and Python on PATH
# are traps that fail loudly, so a build that still reached for them would show.
NOPY="$WORK/nopy"; mkdir -p "$NOPY"
for t in exodus python3 python; do
    printf '#!/bin/sh\necho "%s must not run" >&2; exit 99\n' "$t" > "$NOPY/$t"; chmod +x "$NOPY/$t"
done
export PATH="$NOPY:$PATH"
# A tool: a program plus an importable package, built with the venv's own compiler.
TOOL="$WORK/tool"; mkdir -p "$TOOL/lib"
cat > "$TOOL/hallo.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body:
      - print: ["werkzeug laeuft"]
      - return: 0
EOT
cat > "$TOOL/lib/greet.aiml" <<'EOT'
- def:
    name: greet
    return: i32
    body:
      - print: ["werkzeug-paket"]
      - return: 0
EOT
cat > "$TOOL/exodus.json" <<'EOT'
{
    "$schema": "exodus.project.config-1.0",
    "name": "werkzeug", "version": "0.3.0",
    "output_type": "executable",
    "sources": ["hallo.aiml"],
    "compiler": { "name": "$AIML", "lang_standard": "17", "flags": [] },
    "linker": { "name": "g++", "flags": ["-Wl,-rpath,$ORIGIN/../lib"],
                "libraries": ["aiml", "pthread", "dl"],
                "library_paths": ["$AIML_VENV/lib"] },
    "artifact_in_cwd": true, "optimization": "0", "debug": false,
    "env": { "AIML_MEM_V3": "1" }
}
EOT
cat > "$TOOL/aiml.tool.json" <<'EOT'
{ "name": "werkzeug", "version": "0.3.0",
  "programs": ["werkzeug"], "package": "lib" }
EOT
# The program the build is expected to produce (artifact_in_cwd + name).
V2="$WORK/v2"
"$AIML" venv create "$V2" > /dev/null 2>&1
out=$(AIML_VENV="$V2" "$AIML" venv install werkzeug --path "$TOOL" 2>&1); rc=$?
check "install --path builds and places the program (F68-50/53/54)" \
  '[ $rc -eq 0 ] && [ -x "$V2/bin/werkzeug" ]'
check "built by the venv's aiml build: neither exodus nor Python ran (F68-53, §7)" \
  '! echo "$out" | grep -q "must not run"'
[ $rc -eq 0 ] || echo "$out" | tail -4
check "the program runs out of the venv" \
  'out2=$(env -i "$V2/bin/werkzeug" 2>&1); echo "$out2" | grep -q "werkzeug laeuft"'
check "the package landed in lib/aiml and in the table (F68-54)" \
  '[ -f "$V2/lib/aiml/werkzeug/greet.aiml" ] && grep -q "\"werkzeug\"" "$V2/lib/aiml/aiml.packages.json"'

# F68-126a, the other half: a venv unpacked from the release tarball has no
# `lib/aiml/` -- that directory holds the records of THIS venv, so
# `aiml package` rightly ships none of them.  `asset install`
# creates it since 42f7f551; a TOOL install writes `lib/aiml/<name>/` and
# `aiml.packages.json` and does not.  Its own venv, so a failure here reports
# once instead of taking the ground from every case after it.
VREL="$WORK/vrelease_tool"
"$AIML" venv create "$VREL" > /dev/null 2>&1
rm -rf "$VREL/lib/aiml"
out=$(AIML_VENV="$VREL" "$AIML" venv install werkzeug --path "$TOOL" 2>&1); rc=$?
check "install into a venv without lib/aiml, as the release is unpacked (F68-126a)" \
  '[ $rc -eq 0 ] && [ -f "$VREL/lib/aiml/werkzeug/greet.aiml" ] && [ -f "$VREL/lib/aiml/aiml.packages.json" ]'
[ $rc -eq 0 ] || echo "$out" | tail -3
check "the record names source, commit and files (F68-56)" \
  '[ -f "$V2/lib/aiml/aiml.installed.json" ] && grep -q "path:" "$V2/lib/aiml/aiml.installed.json"'
check "list prints it and marks a path install unreproducible" \
  'lout=$(AIML_VENV="$V2" "$AIML" venv list 2>&1); echo "$lout" | grep -q werkzeug && echo "$lout" | grep -qi "unreprod"'
check "nothing was fetched or built into the venv's layout, only its cache (F68-2/F68-52)" \
  '[ ! -e "$V2/lib/aiml/werkzeug/exodus.json" ] && [ -z "$(find "$V2" -path "$V2/__aiml_cache" -prune -o -name "*.o" -print)" ] && [ ! -e "$WORK/cache" ]'
# package ".": the repository root, so that @name/<dir>/x.aiml means what it says — but
# without what the build left there (F68-54).
V3="$WORK/v3b"; "$AIML" venv create "$V3" > /dev/null 2>&1
printf '{ "name": "werkzeug", "version": "0.3.0", "programs": ["werkzeug"], "package": "." }\n' \
  > "$TOOL/aiml.tool.json"
out=$(AIML_VENV="$V3" "$AIML" venv install werkzeug --path "$TOOL" 2>&1); rc=$?
check "package '.' puts the tree in, @werkzeug/lib/greet.aiml resolves" \
  '[ $rc -eq 0 ] && [ -f "$V3/lib/aiml/werkzeug/lib/greet.aiml" ]'
check "and the build leftovers stay out (out/, __aiml_cache, *.o)" \
  '[ ! -e "$V3/lib/aiml/werkzeug/out" ] && [ ! -e "$V3/lib/aiml/werkzeug/__aiml_cache" ] && [ -z "$(find "$V3/lib/aiml" -name "*.o")" ]'
check "and the program is not shipped twice (bin/ only)" \
  '[ -x "$V3/bin/werkzeug" ] && [ ! -e "$V3/lib/aiml/werkzeug/werkzeug" ]'
printf '{ "name": "werkzeug", "version": "0.3.0", "programs": ["werkzeug"], "package": "lib" }\n' \
  > "$TOOL/aiml.tool.json"
# A working tree is no version: --path rebuilds every time (F68-50/57).
out=$(AIML_VENV="$V2" "$AIML" venv install werkzeug --path "$TOOL" 2>&1); rc=$?
check "a second --path install rebuilds and stays green" \
  '[ $rc -eq 0 ] && [ -x "$V2/bin/werkzeug" ]'
out=$(AIML_VENV="$V2" "$AIML" venv remove werkzeug 2>&1); rc=$?
check "remove deletes exactly what was placed (F68-56)" \
  '[ $rc -eq 0 ] && [ ! -e "$V2/bin/werkzeug" ] && [ ! -d "$V2/lib/aiml/werkzeug" ] && ! grep -q "\"werkzeug\"" "$V2/lib/aiml/aiml.packages.json"'
check "and leaves the venv itself alone" '[ -x "$V2/bin/aiml" ] && [ -f "$V2/env" ]'

echo "── configs: which configurations make the tool (F68-53) ──"
MANY="$WORK/many"; mkdir -p "$MANY"; cp "$TOOL/hallo.aiml" "$MANY/"
cp "$TOOL/exodus.json" "$MANY/exodus-gut.json"
# A source that does not compile.  A source that is MISSING would not do: exodus
# reports errorlevel 0 for a configuration whose sources resolve to nothing and
# writes no artifact (reported 2026-10-31).
printf -- '- def:\n    name: main\n    return: i32\n    body:\n      - this is not aiml\n' > "$MANY/kaputt.aiml"
sed 's|"sources": \["hallo.aiml"\]|"sources": ["kaputt.aiml"]|; s|"name": "werkzeug"|"name": "kaputt"|' \
  "$TOOL/exodus.json" > "$MANY/exodus-kaputt.json"
V5="$WORK/v5"; "$AIML" venv create "$V5" > /dev/null 2>&1
printf '{ "name": "werkzeug", "version": "0.3.0", "programs": ["werkzeug"] }\n' > "$MANY/aiml.tool.json"
out=$(AIML_VENV="$V5" "$AIML" venv install werkzeug --path "$MANY" 2>&1); rc=$?
check "without configs a broken configuration fails the install (--all)" '[ $rc -ne 0 ]'
printf '{ "name": "werkzeug", "version": "0.3.0", "configs": ["exodus-gut.json"], "programs": ["werkzeug"] }\n' \
  > "$MANY/aiml.tool.json"
out=$(AIML_VENV="$V5" "$AIML" venv install werkzeug --path "$MANY" 2>&1); rc=$?
check "configs builds exactly those; the broken one is left alone (F68-53)" \
  '[ $rc -eq 0 ] && [ -x "$V5/bin/werkzeug" ]'
check "the named configuration shows up in the build output" 'echo "$out" | grep -q "exodus-gut.json"'
printf '{ "name": "werkzeug", "version": "0.3.0", "configs": ["exodus-weg.json"], "programs": ["werkzeug"] }\n' \
  > "$MANY/aiml.tool.json"
out=$(AIML_VENV="$V5" "$AIML" venv install werkzeug --path "$MANY" 2>&1); rc=$?
check "a configs entry that is not there is refused, named (F68-53)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "exodus-weg.json"'

echo "── files: other build outputs (F68-54a) ──"
# A tool that is only data: no programs, so no build runs.
DAT="$WORK/daten"; mkdir -p "$DAT/out/client" "$DAT/data" "$DAT/tools"
printf 'client v1\n' > "$DAT/out/client/client.js"
printf 'wasm v1\n' > "$DAT/out/client/client.wasm"
printf 'lies mich\n' > "$DAT/data/readme.txt"
printf '#!/bin/sh\necho start\n' > "$DAT/tools/run.sh"; chmod 755 "$DAT/tools/run.sh"
chmod 600 "$DAT/data/readme.txt"
cat > "$DAT/aiml.tool.json" <<'EOT'
{ "name": "daten", "version": "1.0.0",
  "files": [
    { "from": "out/client/client.js",   "to": "share/daten/client/" },
    { "from": "out/client/client.wasm", "to": "share/daten/client/" },
    { "from": "data/readme.txt",        "to": "share/daten/README" },
    { "from": "tools/run.sh",           "to": "share/daten/run.sh" }
  ] }
EOT
VF="$WORK/vfiles"; "$AIML" venv create "$VF" > /dev/null 2>&1
out=$(AIML_VENV="$VF" "$AIML" venv install daten --path "$DAT" 2>&1); rc=$?
check "files alone are enough for an install (F68-54a)" '[ $rc -eq 0 ]'
[ $rc -eq 0 ] || echo "$out" | tail -3
check "a 'to' ending in / keeps the file's name" \
  'cmp -s "$DAT/out/client/client.js" "$VF/share/daten/client/client.js" && cmp -s "$DAT/out/client/client.wasm" "$VF/share/daten/client/client.wasm"'
check "any other 'to' is the file's full name" 'cmp -s "$DAT/data/readme.txt" "$VF/share/daten/README"'
check "an executable source is 0755, any other 0644" \
  '[ "$(stat -c %a "$VF/share/daten/run.sh")" = 755 ] && [ "$(stat -c %a "$VF/share/daten/README")" = 644 ]'
check "the record lists every placed file (F68-56)" \
  'grep -q "share/daten/client/client.js" "$VF/lib/aiml/aiml.installed.json" && grep -q "share/daten/README" "$VF/lib/aiml/aiml.installed.json" && grep -q "share/daten/run.sh" "$VF/lib/aiml/aiml.installed.json"'
check "no temp files left (F68-12)" '[ -z "$(find "$VF" -name "*.tmp.*")" ]'
# an update: one file dropped from the manifest, one changed (F68-57)
printf 'client v2\n' > "$DAT/out/client/client.js"
sed -i '/readme.txt/d' "$DAT/aiml.tool.json"
out=$(AIML_VENV="$VF" "$AIML" venv install daten --path "$DAT" 2>&1); rc=$?
check "an update replaces the files" '[ $rc -eq 0 ] && grep -q "client v2" "$VF/share/daten/client/client.js"'
check "and a file no longer listed is gone" '[ ! -e "$VF/share/daten/README" ]'
out=$(AIML_VENV="$VF" "$AIML" venv remove daten 2>&1); rc=$?
check "remove deletes the files and the directories they leave empty" \
  '[ $rc -eq 0 ] && [ ! -e "$VF/share" ]'
check "and leaves the venv itself alone" '[ -x "$VF/bin/aiml" ] && [ -f "$VF/env" ]'
# what `to` may not name, and what `from` must be — each refused before anything is placed
refuse_files() {   # <what> <files-json> <grep>
    printf '{ "name": "daten", "files": [ { "from": "tools/run.sh", "to": "share/ok/run.sh" }, %s ] }\n' "$2" > "$DAT/aiml.tool.json"
    out=$(AIML_VENV="$VF" "$AIML" venv install daten --path "$DAT" 2>&1); rc=$?
    want="$3"   # check evals its condition in its own frame, where $3 is not ours
    check "$1" '[ $rc -ne 0 ] && echo "$out" | grep -q -- "$want" && [ ! -e "$VF/share/ok/run.sh" ]'
}
refuse_files "'to' = kontor.env is refused" '{ "from": "data/readme.txt", "to": "kontor.env" }' "kontor.env"
refuse_files "a 'from' outside the project is refused" '{ "from": "../daten/data/readme.txt", "to": "share/x/" }' "inside the project"
refuse_files "a pattern that matches nothing is refused, named" '{ "from": "out/**/*.nix", "to": "share/x" }' 'matches no file'
refuse_files "'to' = env is refused" '{ "from": "data/readme.txt", "to": "env" }' "env"
refuse_files "'to' with .. is refused" '{ "from": "data/readme.txt", "to": "share/../../x" }' "share/../../x"
refuse_files "an absolute 'to' is refused" '{ "from": "data/readme.txt", "to": "/tmp/x" }' "/tmp/x"
refuse_files "a missing 'from' is refused, named" '{ "from": "out/gibtsnicht.js", "to": "share/x/" }' "out/gibtsnicht.js"
refuse_files "two entries with one target are refused" '{ "from": "data/readme.txt", "to": "share/ok/run.sh" }' "share/ok/run.sh"
refuse_files "an entry without 'from' is refused" '{ "to": "share/x" }' "from"
# directories, patterns, no `to`, and anywhere in the venv (F68-54a)
mkdir -p "$DAT/baum/tief" "$DAT/baum/leer"; printf 'a\n' > "$DAT/baum/a.txt"; printf 'b\n' > "$DAT/baum/tief/b.txt"; printf 'c\n' > "$DAT/baum/tief/c.md"
files_ok() { printf '{ "name": "daten", "files": [ %s ] }\n' "$1" > "$DAT/aiml.tool.json"
             out=$(AIML_VENV="$VF" "$AIML" venv install daten --path "$DAT" 2>&1); rc=$?; }
files_ok '{ "from": "baum", "to": "lib/daten" }, { "from": "baum/**/*.txt", "to": "share/muster" }, { "from": "data/readme.txt" }'
check "a directory is placed with everything in it, also under lib/" \
  '[ $rc -eq 0 ] && [ -f "$VF/lib/daten/a.txt" ] && [ -f "$VF/lib/daten/tief/b.txt" ] && [ -f "$VF/lib/daten/tief/c.md" ]'
[ $rc -eq 0 ] || echo "$out" | tail -3
check "a pattern keeps the directories from its first wildcard on" \
  '[ -f "$VF/share/muster/a.txt" ] && [ -f "$VF/share/muster/tief/b.txt" ] && [ ! -e "$VF/share/muster/tief/c.md" ]'
check "without 'to' the path stays the same" '[ -f "$VF/data/readme.txt" ]'
check "the record names every single file (F68-56)" \
  'grep -q "lib/daten/tief/b.txt" "$VF/lib/aiml/aiml.installed.json" && grep -q "share/muster/tief/b.txt" "$VF/lib/aiml/aiml.installed.json"'
refuse_files "two entries that meet at one target are refused" '{ "from": "baum", "to": "share/z" }, { "from": "baum/*.txt", "to": "share/z" }' "two files at share/z/a.txt"
AIML_VENV="$VF" "$AIML" venv remove daten > /dev/null 2>&1
check "remove takes the directories they leave empty, under lib/ too" \
  '[ ! -e "$VF/lib/daten" ] && [ ! -e "$VF/share" ] && [ ! -e "$VF/data" ] && [ -d "$VF/lib/aiml" ]'
# what is there already stays; other contents get a warning
mkdir -p "$VF/share/own"; printf 'mine\n' > "$VF/share/own/x"; cp "$DAT/data/readme.txt" "$VF/share/own/gleich"
files_ok '{ "from": "data/readme.txt", "to": "share/own/x" }, { "from": "data/readme.txt", "to": "share/own/gleich" }, { "from": "data/readme.txt", "to": "lib/libaiml.so" }, { "from": "tools/run.sh", "to": "share/own/neu" }'
check "a file the venv has already is not overwritten, with a warning" \
  '[ $rc -eq 0 ] && grep -q mine "$VF/share/own/x" && echo "$out" | grep -q "warning: share/own/x is in the venv already"'
check "the runtime cannot be replaced this way" 'cmp -s "$(dirname "$AIML")/../libaiml/libaiml.so" "$VF/lib/libaiml.so"'
check "the same contents need no warning" '! echo "$out" | grep -q gleich'
check "the rest of the install is placed" '[ -x "$VF/share/own/neu" ]'
AIML_VENV="$VF" "$AIML" venv remove daten > /dev/null 2>&1
check "remove leaves what was there before" '[ -f "$VF/share/own/x" ] && [ -f "$VF/share/own/gleich" ] && [ ! -e "$VF/share/own/neu" ]'
rm -rf "$VF/share"
ANDERE="$WORK/andere"; mkdir -p "$ANDERE"; printf 'andere\n' > "$ANDERE/a.txt"
printf '{ "name": "andere", "files": [ { "from": "a.txt", "to": "share/geteilt/a.txt" } ] }\n' > "$ANDERE/aiml.tool.json"
AIML_VENV="$VF" "$AIML" venv install andere --path "$ANDERE" > /dev/null 2>&1
files_ok '{ "from": "data/readme.txt", "to": "share/geteilt/a.txt" }'
check "another install's file stays, the warning names it" \
  '[ $rc -eq 0 ] && grep -q andere "$VF/share/geteilt/a.txt" && echo "$out" | grep -q "placed by .andere."'
printf 'andere\n' > "$DAT/data/gleich.txt"
files_ok '{ "from": "data/gleich.txt", "to": "share/geteilt/a.txt" }'
AIML_VENV="$VF" "$AIML" venv remove andere > /dev/null 2>&1
check "the same file of two installs is shared: it goes with the last one" '[ $rc -eq 0 ] && [ -f "$VF/share/geteilt/a.txt" ]'
AIML_VENV="$VF" "$AIML" venv remove daten > /dev/null 2>&1
check "and then it is gone" '[ ! -e "$VF/share" ]'
out=$(AIML_VENV="$VF" "$AIML" venv install aiml --path "$DAT" 2>&1); rc=$?
printf '{ "name": "aiml", "files": [ { "from": "data/readme.txt" } ] }\n' > "$DAT/aiml.tool.json"
out=$(AIML_VENV="$VF" "$AIML" venv install aiml --path "$DAT" 2>&1); rc=$?
check "aiml itself is no tool to install: venv update" '[ $rc -ne 0 ] && echo "$out" | grep -q "venv update"'

echo "── the venv's environment (F68-185/186) ──"
VE="$WORK/venvenv"; "$AIML" venv create "$VE" > /dev/null 2>&1
mkdir -p "$WORK/envp"; printf -- '- call: [sys.exit, 42]\n' > "$WORK/envp/p.aiml"
cat > "$WORK/envp/exodus.json" <<'EOT'
{ "$schema": "exodus.project.config-1.0", "name": "envp", "version": "0.1.0", "output_type": "executable",
  "sources": ["p.aiml"], "artifact_in_cwd": true, "compiler": { "name": "$AIML" },
  "linker": { "name": "cc", "library_paths": ["$AIML_VENV/lib"], "libraries": ["aiml"] },
  "entrypoint": "echo \"E|$AIML_VENV|$AIML|$(command -v aiml)|\"" }
EOT
out=$(cd "$WORK/envp" && env -i HOME="$WORK" PATH=/usr/bin:/bin AIML_MEM_V3=1 "$VE/bin/aiml" build --run 2>&1); rc=$?
check "<venv>/bin/aiml build works without a loaded env, what it starts finds aiml (F68-185)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -qF "E|$VE|$VE/bin/aiml|$VE/bin/aiml|"'
[ $rc -eq 0 ] || echo "$out" | tail -4
out=$(cd "$WORK/envp" && env -i HOME="$WORK" PATH=/usr/bin:/bin AIML_MEM_V3=1 AIML_VENV="$V2" AIML="$V2/bin/aiml" "$VE/bin/aiml" build --run 2>&1); rc=$?
check "its own venv wins over another active one, as a whole" '[ $rc -eq 0 ] && echo "$out" | grep -qF "E|$VE|$VE/bin/aiml|$VE/bin/aiml|"'
out=$(AIML_VENV="$V2" "$VE/bin/aiml" venv list 2>&1)
check "a venv verb still works on the venv AIML_VENV names (F68-3)" 'echo "$out" | grep -qE "^werkzeug|in $V2\$"'
cat > "$WORK/zeig.sh" <<'EOT'
#!/bin/sh
echo "S|$AIML_VENV|$AIML|$(command -v aiml)|$MEINE|"
[ -z "$NOCHMAL" ] || NOCHMAL= aiml venv activate
EOT
chmod +x "$WORK/zeig.sh"
out=$(env -i HOME="$WORK" PATH=/usr/bin:/bin SHELL="$WORK/zeig.sh" MEINE=bleibt "$VE/bin/aiml" venv activate 2>&1); rc=$?
check "activate starts \$SHELL with the venv's variables and the caller's (F68-186)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -qF "S|$VE|$VE/bin/aiml|$VE/bin/aiml|bleibt|"'
out=$(env -i HOME="$WORK" PATH=/usr/bin:/bin SHELL="$WORK/zeig.sh" NOCHMAL=1 "$VE/bin/aiml" venv activate 2>&1); rc=$?
check "activate in its own shell starts no second one" \
  '[ $rc -eq 0 ] && [ "$(echo "$out" | grep -c "^S|")" = 1 ] && echo "$out" | grep -q "active in this shell already"'
out=$("$AIML" venv activate 2>&1); rc=$?
check "activate of an aiml in no venv is refused" '[ $rc -ne 0 ] && echo "$out" | grep -q "lies in no venv"'

echo "── refusing (F68-54/53/51/6.1) ──"
NOMAN="$WORK/noman"; mkdir -p "$NOMAN"; cp "$TOOL/exodus.json" "$TOOL/hallo.aiml" "$NOMAN/"
out=$(AIML_VENV="$V2" "$AIML" venv install nomanifest --path "$NOMAN" 2>&1); rc=$?
check "a tree without aiml.tool.json is refused, named (F68-54)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "aiml.tool.json"'
WRONGNAME="$WORK/wrongname"; mkdir -p "$WRONGNAME"
cp "$TOOL/exodus.json" "$TOOL/hallo.aiml" "$WRONGNAME/"
printf '{ "name": "anders", "programs": ["werkzeug"] }\n' > "$WRONGNAME/aiml.tool.json"
out=$(AIML_VENV="$V2" "$AIML" venv install werkzeug --path "$WRONGNAME" 2>&1); rc=$?
check "a manifest whose name disagrees is refused (F68-54)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "anders"'
HARDWIRED="$WORK/hardwired"; mkdir -p "$HARDWIRED"
cp "$TOOL/hallo.aiml" "$TOOL/aiml.tool.json" "$HARDWIRED/"
sed 's|"\$AIML"|"../aiml/out/aiml/aiml"|' "$TOOL/exodus.json" > "$HARDWIRED/exodus.json"
out=$(AIML_VENV="$V2" "$AIML" venv install werkzeug --path "$HARDWIRED" 2>&1); rc=$?
check "a config naming a build tree is refused with F68-23 (F68-53)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "F68-23"'
out=$(AIML_VENV="$V2" "$AIML" venv install kon --kontor http://127.0.0.1:1 2>&1); rc=$?
check "a kontor that gives no answer is refused, named (F68-62)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "127.0.0.1:1"'
out=$(AIML_VENV="$V2" "$AIML" venv install --all 2>&1); rc=$?
check "install --all without a source is refused (F68-66)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q -- "--kontor"'
out=$(AIML_VENV="$V2" "$AIML" venv remove gibtsnicht 2>&1); rc=$?
check "removing something that is not installed is refused" '[ $rc -ne 0 ]'

echo "── install --all --path (F68-68) ──"
ALLD="$WORK/alltools"; mkdir -p "$ALLD/a-werkzeug" "$ALLD/b-zweites" "$ALLD/c-nix"
cp -r "$TOOL/." "$ALLD/a-werkzeug/"; rm -rf "$ALLD/a-werkzeug/out" "$ALLD/a-werkzeug/werkzeug"
cp "$TOOL/hallo.aiml" "$ALLD/b-zweites/"
sed 's|"name": "werkzeug"|"name": "zweites"|' "$TOOL/exodus.json" > "$ALLD/b-zweites/exodus.json"
printf '{ "name": "zweites", "version": "1.0.0", "programs": ["zweites"] }\n' > "$ALLD/b-zweites/aiml.tool.json"
printf 'kein werkzeug\n' > "$ALLD/c-nix/README"
VALL="$WORK/vall"; "$AIML" venv create "$VALL" > /dev/null 2>&1
out=$(AIML_VENV="$VALL" "$AIML" venv install --all --path "$ALLD" 2>&1); rc=$?
check "install --all --path installs every tool in the directory (F68-68)" \
  '[ $rc -eq 0 ] && [ -x "$VALL/bin/werkzeug" ] && [ -x "$VALL/bin/zweites" ]'
[ $rc -eq 0 ] || echo "$out" | tail -6
check "a directory without aiml.tool.json is skipped with a line (F68-68)" 'echo "$out" | grep -q "c-nix"'
check "the closing line counts installed, skipped and failed (F68-68)" \
  'echo "$out" | tail -1 | grep -q "2 installed" && echo "$out" | tail -1 | grep -q "1 skipped" && echo "$out" | tail -1 | grep -q "0 failed"'
out=$(AIML_VENV="$VALL" "$AIML" venv install --all --path "$ALLD/b-zweites" 2>&1); rc=$?
check "a directory that is a tool itself is that one tool (F68-68)" '[ $rc -eq 0 ] && echo "$out" | tail -1 | grep -q "1 installed"'

echo "── libraries from apt packages land in the venv (F68-58, F68-58a) ──"
if command -v dpkg-deb >/dev/null && command -v ldd >/dev/null && [ -x /usr/bin/python3 ]; then
    DEBS="$WORK/debs"; PKR="$WORK/pk_rt"; mkdir -p "$DEBS" "$PKR/usr/lib/x86_64-linux-gnu" "$PKR/DEBIAN"
    printf 'int fakez(int x) { return x + 1; }\n' > "$WORK/fz.c"
    cc -shared -fPIC -Wl,-soname,libfakez.so.1 "$WORK/fz.c" -o "$PKR/usr/lib/x86_64-linux-gnu/libfakez.so.1.0"
    ln -s libfakez.so.1.0 "$PKR/usr/lib/x86_64-linux-gnu/libfakez.so.1"
    ln -s libfakez.so.1 "$PKR/usr/lib/x86_64-linux-gnu/libfakez.so"
    printf 'Package: libfakez1\nVersion: 2.0-1\nArchitecture: amd64\nMaintainer: t <t@t>\nDescription: t\n' > "$PKR/DEBIAN/control"
    dpkg-deb --root-owner-group --build "$PKR" "$DEBS/libfakez1_2.0-1_amd64.deb" > /dev/null
    DIG=$(sha256sum "$DEBS/libfakez1_2.0-1_amd64.deb" | cut -d' ' -f1)
    PORT=$(/usr/bin/python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
    (cd "$DEBS" && exec /usr/bin/python3 -m http.server "$PORT" --bind 127.0.0.1 > /dev/null 2>&1) & HSRV=$!
    for _ in $(seq 50); do (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null && break; sleep 0.1; done
    LT="$WORK/libtool"; mkdir -p "$LT"
    printf 'int fakez(int x);\nint main(void) { return fakez(6); }\n' > "$LT/main.c"
    cat > "$LT/exodus.json" <<EOT
{
    "\$schema": "exodus.project.config-1.0",
    "name": "fzprog", "version": "1.0.0", "output_type": "executable",
    "sources": ["main.c"],
    "apt_packages": [{ "name": "libfakez1", "version": "2.0-1", "arch": "amd64", "digest": "$DIG" }],
    "compiler": { "name": "cc", "flags": [] },
    "linker": { "name": "cc", "flags": ["-Wl,-rpath,\$ORIGIN/../lib"], "libraries": ["fakez"],
                "library_paths": ["__exodus_cache/apt/libfakez1/amd64/2.0-1/payload/usr/lib/x86_64-linux-gnu"] },
    "artifact_in_cwd": true
}
EOT
    printf '{ "name": "fzprog", "version": "1.0.0", "programs": ["fzprog"] }\n' > "$LT/aiml.tool.json"
    V7="$WORK/v7"; "$AIML" venv create "$V7" > /dev/null 2>&1
    out=$(AIML_DEB_URL="http://127.0.0.1:$PORT" AIML_VENV="$V7" "$AIML" venv install fzprog --path "$LT" 2>&1); rc=$?
    kill $HSRV 2>/dev/null; wait $HSRV 2>/dev/null
    check "a tool with an apt package installs, no root (F68-58)" '[ $rc -eq 0 ] && [ -x "$V7/bin/fzprog" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -6
    check "the library it loads from the cache is in <venv>/lib under its SONAME, as a file (F68-58a)" \
      '[ -f "$V7/lib/libfakez.so.1" ] && [ ! -L "$V7/lib/libfakez.so.1" ]'
    check "libc is not copied (F68-58a)" '[ ! -e "$V7/lib/libc.so.6" ]'
    check "the record lists the library (F68-58a)" 'grep -q "lib/libfakez.so.1" "$V7/lib/aiml/aiml.installed.json"'
    rm -rf "$V7/__exodus_cache" "$V7/__aiml_cache"
    check "the program runs with the cache gone, from \$ORIGIN/../lib (F68-58a)" 'env -i "$V7/bin/fzprog"; [ $? -eq 7 ]'
    out=$(AIML_VENV="$V7" "$AIML" venv remove fzprog 2>&1); rc=$?
    check "remove takes the library out again (F68-58a)" '[ $rc -eq 0 ] && [ ! -e "$V7/lib/libfakez.so.1" ] && [ -f "$V7/lib/libaiml.so" ]'
else
    echo "  skip apt libraries into the venv (no dpkg-deb, ldd or python3)"
fi

echo "── install from a git repository (F68-50/51/52) ──"
if command -v git > /dev/null 2>&1; then
  REPO="$WORK/repo.git"
  git init -q --bare "$REPO"
  SRC="$WORK/src"; cp -r "$TOOL" "$SRC"; rm -rf "$SRC/out" "$SRC/__aiml_cache" "$SRC/werkzeug"
  (cd "$SRC" && git init -q && git add -A \
     && git -c user.email=t@e -c user.name=t commit -qm one \
     && git push -q "$REPO" HEAD:refs/heads/main) > /dev/null 2>&1
  SHA=$(git -C "$SRC" rev-parse HEAD)
  V4="$WORK/v4"; "$AIML" venv create "$V4" > /dev/null 2>&1
  out=$(AIML_VENV="$V4" "$AIML" venv install werkzeug --git "$REPO" --ref main 2>&1); rc=$?
  check "install --git clones, builds and places it" '[ $rc -eq 0 ] && [ -x "$V4/bin/werkzeug" ]'
  [ $rc -eq 0 ] || echo "$out" | tail -4
  check "the record pins the resolved commit (F68-50)" \
    'grep -q "$SHA" "$V4/lib/aiml/aiml.installed.json"'
  check "the clone lives in the venv's cache, not in its layout (F68-2/F68-52)" \
    '[ -d "$V4/__aiml_cache/venv_tools/werkzeug/$SHA" ] && [ ! -e "$V4/src" ]'
  out=$(AIML_VENV="$V4" "$AIML" venv install werkzeug --git "$REPO" --ref main 2>&1); rc=$?
  check "the same commit again is a real no-op (F68-57)" \
    '[ $rc -eq 0 ] && echo "$out" | grep -qi "already"'
  out=$(AIML_VENV="$V4" "$AIML" venv install werkzeug --git "$REPO" --ref gibtsnicht 2>&1); rc=$?
  check "an unknown ref is refused, named" '[ $rc -ne 0 ] && echo "$out" | grep -q gibtsnicht'
  out=$(AIML_VENV="$V4" "$AIML" venv list 2>&1)
  check "list shows the commit for a git install" 'echo "$out" | grep -q "$SHA"'
else
  echo "  skip git install (no git)"
fi

echo "── §6.1: kontor as a source ──"
# kontor's read side is served by kontor_stub.aiml out of a tree in kontor's
# shape, so this needs no kontor — and tests against the real routes.
SRC="$WORK/src"; mkdir -p "$SRC/werkzeug-0.2.0/lib"
cp "$TOOL/hallo.aiml" "$TOOL/exodus.json" "$SRC/werkzeug-0.2.0/"
cp "$TOOL/lib/greet.aiml" "$SRC/werkzeug-0.2.0/lib/"
printf '{ "name": "werkzeug", "version": "0.2.0", "programs": ["werkzeug"], "package": "lib" }\n' \
  > "$SRC/werkzeug-0.2.0/aiml.tool.json"
cp -r "$SRC/werkzeug-0.2.0" "$SRC/werkzeug-0.1.0"
sed -i 's/0\.2\.0/0.1.0/' "$SRC/werkzeug-0.1.0/aiml.tool.json"
pack() { tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -C "$1" -czf "$2" "$3"; }

SRV="$WORK/kontor"
for v in 0.1.0 0.2.0; do
    mkdir -p "$SRV/exodus/werkzeug/$v"
    cp "$TOOL/exodus.json" "$SRV/exodus/werkzeug/$v/exodus.json"
    pack "$SRC" "$SRV/exodus/werkzeug/$v/package" "werkzeug-$v"
done
# a project in kontor that is no aiml tool: no aiml.tool.json in its archive
mkdir -p "$SRV/exodus/fremd/1.0.0" "$SRC/fremd-1.0.0"
printf 'just text\n' > "$SRC/fremd-1.0.0/README"
cp "$TOOL/exodus.json" "$SRV/exodus/fremd/1.0.0/exodus.json"
pack "$SRC" "$SRV/exodus/fremd/1.0.0/package" "fremd-1.0.0"
# an archive that is no single tree
mkdir -p "$SRV/exodus/zweibaum/1.0.0" "$SRC/zwei/a" "$SRC/zwei/b"
cp "$TOOL/exodus.json" "$SRV/exodus/zweibaum/1.0.0/exodus.json"
tar --sort=name --mtime=@0 -C "$SRC/zwei" -czf "$SRV/exodus/zweibaum/1.0.0/package" a b
mkdir -p "$SRV/api/v1"
cat > "$SRV/api/v1/graph" <<'EOT'
{"projects":[{"name":"werkzeug","version":"0.2.0","dependencies":[],"apt_packages":[]},
             {"name":"fremd","version":"1.0.0","dependencies":[],"apt_packages":[]}]}
EOT

PORT=$((18600 + RANDOM % 300))
KONTOR_STUB_DIR="$SRV" KONTOR_STUB_TOKEN=stub-writer KONTOR_STUB_ADMIN_TOKEN=stub-admin AIML_MEM_V3=1 "$AIML" tests/venv/kontor_stub.aiml -- "$PORT" \
  > "$WORK/stub.log" 2>&1 &
STUB=$!
trap 'kill $STUB 2>/dev/null; rm -rf "$WORK"' EXIT
URL="http://127.0.0.1:$PORT"
up=0
for _ in $(seq 100); do
    curl -fs -o /dev/null "$URL/api/v1/graph" && { up=1; break; }
    sleep 0.2
done
if [ "$up" -ne 1 ]; then
    bad "the kontor stub comes up"
    head -5 "$WORK/stub.log"
else
    ok "the kontor stub comes up"
    V6="$WORK/v6"; "$AIML" venv create "$V6" > /dev/null 2>&1
    out=$(AIML_VENV="$V6" "$AIML" venv install werkzeug --kontor "$URL" 2>&1); rc=$?
    check "install --kontor takes the newest version from the graph (F68-61)" \
      '[ $rc -eq 0 ] && [ -x "$V6/bin/werkzeug" ] && grep -q "\"version\": \"0.2.0\"" "$V6/lib/aiml/aiml.installed.json"'
    check "the package landed and the program runs out of the venv" \
      '[ -f "$V6/lib/aiml/werkzeug/greet.aiml" ] && env -i "$V6/bin/werkzeug" 2>&1 | grep -q "werkzeug laeuft"'
    check "the record says kontor and the digest of the bytes (F68-65)" \
      'grep -q "\"source\": \"kontor:$URL\"" "$V6/lib/aiml/aiml.installed.json" && grep -q "sha256:" "$V6/lib/aiml/aiml.installed.json"'
    out=$(AIML_VENV="$V6" "$AIML" venv list 2>&1)
    check "list shows the digest and does not call it unreproducible (F68-65)" \
      'echo "$out" | grep -q "sha256:" && ! echo "$out" | grep -qi "unreprod"'
    check "nothing was fetched into the venv (F68-52)" \
      '[ -f "$V6/__aiml_cache/venv_tools/werkzeug/kontor-0.2.0/package.tar.gz" ] && [ -z "$(find "$V6" -path "$V6/__aiml_cache" -prune -o -name "*.tar.gz" -print)" ]'
    out=$(AIML_VENV="$V6" "$AIML" venv install werkzeug --kontor "$URL" 2>&1); rc=$?
    check "the same digest again is a no-op (F68-57/65)" \
      '[ $rc -eq 0 ] && echo "$out" | grep -qi "already"'
    out=$(AIML_VENV="$V6" "$AIML" venv install werkzeug --kontor "$URL" --version 0.1.0 2>&1); rc=$?
    check "--version names one, and it replaces (F68-61/57)" \
      '[ $rc -eq 0 ] && grep -q "\"version\": \"0.1.0\"" "$V6/lib/aiml/aiml.installed.json"'
    out=$(AIML_VENV="$V6" "$AIML" venv install werkzeug --kontor "$URL" --version 9.9.9 2>&1); rc=$?
    check "a version kontor does not have is refused with its status (F68-62)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "404"'
    out=$(AIML_VENV="$V6" "$AIML" venv install zweibaum --kontor "$URL" --version 1.0.0 2>&1); rc=$?
    check "an archive with two top-level entries is refused (F68-62)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "one directory"'
    out=$(AIML_VENV="$V6" "$AIML" venv install nixda --kontor "$URL" 2>&1); rc=$?
    check "a project kontor does not know is refused, named (F68-61)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "nixda"'

    V7="$WORK/v7"; "$AIML" venv create "$V7" > /dev/null 2>&1
    out=$(AIML_VENV="$V7" "$AIML" venv install --all --kontor "$URL" 2>&1); rc=$?
    check "install --all installs the tools (F68-66)" \
      '[ $rc -eq 0 ] && [ -x "$V7/bin/werkzeug" ]'
    check "and skips what is no aiml tool, with a line (F68-66)" \
      'echo "$out" | grep -q "fremd" && echo "$out" | grep -q "aiml.tool.json"'
    check "and counts what it did" 'echo "$out" | grep -q "1 installed, 1 skipped, 0 failed"'

    echo "── §6.3: publish to kontor ──"
    if command -v git > /dev/null; then
        PUB="$WORK/pub"; cp -r "$TOOL" "$PUB"
        sed -i 's/"werkzeug"/"pubtool"/; s/"0\.3\.0"/"1.0.0"/' "$PUB/exodus.json"
        printf '{ "name": "pubtool", "version": "1.0.0", "programs": ["pubtool"], "package": "lib" }\n' \
          > "$PUB/aiml.tool.json"
        git -C "$PUB" init -q
        git -C "$PUB" add -A
        git -C "$PUB" -c user.name=t -c user.email=t@t commit -qm v1
        echo "scratch" > "$PUB/untracked.txt"
        pub() { env KONTOR_TOKEN="${1}" AIML_VENV="$V6" "$AIML" venv publish --path "$PUB" --kontor "$URL" 2>&1; }

        out=$(env -u KONTOR_TOKEN AIML_VENV="$V6" "$AIML" venv publish --path "$PUB" --kontor "$URL" 2>&1); rc=$?
        check "publish without \$KONTOR_TOKEN is refused, named (F68-74)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -q KONTOR_TOKEN'
        out=$(pub wrong); rc=$?
        check "a token kontor does not take: the status and kontor's word (F68-74)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -q "401"'
        out=$(KONTOR_TOKEN=stub-writer AIML_VENV="$V6" "$AIML" venv publish nicht-pubtool --path "$PUB" --kontor "$URL" 2>&1); rc=$?
        check "a name that is not the manifest's is refused (F68-70)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -q "pubtool"'
        sed -i 's/1\.0\.0/1.0.9/' "$PUB/exodus.json"
        out=$(pub stub-writer); rc=$?
        check "exodus.json and aiml.tool.json must agree on the version (F68-71)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -q "1.0.9"'
        git -C "$PUB" checkout -q exodus.json
        echo "# changed" >> "$PUB/hallo.aiml"
        out=$(pub stub-writer); rc=$?
        check "uncommitted changes are refused (F68-72)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -q "uncommitted"'
        git -C "$PUB" checkout -q hallo.aiml

        out=$(pub stub-writer); rc=$?
        check "publish puts manifest and package where install looks (F68-71)" \
          '[ $rc -eq 0 ] && [ -f "$SRV/exodus/pubtool/1.0.0/exodus.json" ] && [ -f "$SRV/exodus/pubtool/1.0.0/package" ]'
        [ $rc -eq 0 ] || echo "$out" | tail -3
        check "the manifest is the repository's exodus.json (F68-71)" \
          'cmp -s "$PUB/exodus.json" "$SRV/exodus/pubtool/1.0.0/exodus.json"'
        lst=$(tar -tzf "$SRV/exodus/pubtool/1.0.0/package" 2>/dev/null)
        check "the package is one tree <name>-<version>/ of what git tracks (F68-72)" \
          'echo "$lst" | grep -qx "pubtool-1.0.0/aiml.tool.json" && echo "$lst" | grep -qx "pubtool-1.0.0/lib/greet.aiml" && ! echo "$lst" | grep -q untracked && [ -z "$(echo "$lst" | grep -v "^pubtool-1.0.0/")" ]'
        check "the line names the digest of the bytes kontor got" \
          'echo "$out" | grep -q "sha256:$(sha256sum "$SRV/exodus/pubtool/1.0.0/package" | cut -d" " -f1)"'
        check "no staging left inside the venv (F68-52)" '[ -z "$(find "$V6" -path "$V6/__aiml_cache" -prune -o -name "*.tar*" -print)" ]'

        cp "$SRV/exodus/pubtool/1.0.0/package" "$WORK/first.pkg"
        out=$(pub stub-writer); rc=$?
        check "a published version is not replaced (F68-73)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -q "already" && cmp -s "$WORK/first.pkg" "$SRV/exodus/pubtool/1.0.0/package"'

        # F68-76: --overwrite leaves the verdict to kontor — a writer still gets 409,
        # the admin replaces.  A new commit, so the bytes differ.
        echo "# 1.0.0, second take" >> "$PUB/hallo.aiml"
        git -C "$PUB" -c user.name=t -c user.email=t@t commit -qam "v1 again"
        pubo() { env KONTOR_TOKEN="${1}" AIML_VENV="$V6" "$AIML" venv publish --path "$PUB" --kontor "$URL" --overwrite 2>&1; }
        out=$(pubo stub-writer); rc=$?
        check "--overwrite with a writer token: kontor's 409, the admin right named (F68-76)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -q "409" && echo "$out" | grep -q "admin" && cmp -s "$WORK/first.pkg" "$SRV/exodus/pubtool/1.0.0/package"'
        out=$(pubo stub-admin); rc=$?
        check "--overwrite with an admin token replaces, and says so (F68-76)" \
          '[ $rc -eq 0 ] && echo "$out" | grep -q "^replaced pubtool 1.0.0" && ! cmp -s "$WORK/first.pkg" "$SRV/exodus/pubtool/1.0.0/package"'
        [ $rc -eq 0 ] || echo "$out" | tail -3
        out=$(AIML_VENV="$V6" "$AIML" venv install pubtool --kontor "$URL" --version 1.0.0 --overwrite 2>&1); rc=$?
        check "--overwrite belongs to publish only" '[ $rc -ne 0 ]'
        mkdir -p "$SRV/exodus/pubtool/0.9.0"; echo '{"deleted_ms":1}' > "$SRV/exodus/pubtool/0.9.0/tombstone.json"
        sed -i 's/1\.0\.0/0.9.0/' "$PUB/exodus.json" "$PUB/aiml.tool.json"
        git -C "$PUB" -c user.name=t -c user.email=t@t commit -qam v0.9.0
        out=$(pub stub-writer); rc=$?
        check "a deleted version is refused with its own reason (F68-73, kontor 410)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -q "deleted"'
        out=$(pubo stub-admin); rc=$?
        check "and the admin may write it again (F68-76)" \
          '[ $rc -eq 0 ] && [ -f "$SRV/exodus/pubtool/0.9.0/package" ] && [ ! -f "$SRV/exodus/pubtool/0.9.0/tombstone.json" ]'
        sed -i 's/0\.9\.0/1.0.0/' "$PUB/exodus.json" "$PUB/aiml.tool.json"
        git -C "$PUB" -c user.name=t -c user.email=t@t commit -qam "back to 1.0.0"

        sed -i 's/1\.0\.0/1.0.1/' "$PUB/exodus.json" "$PUB/aiml.tool.json"
        git -C "$PUB" -c user.name=t -c user.email=t@t commit -qam v1.0.1
        out=$(pub stub-writer); rc=$?
        check "a new version is published next to it" \
          '[ $rc -eq 0 ] && [ -f "$SRV/exodus/pubtool/1.0.1/package" ]'
        rm -rf "$WORK/x1" "$WORK/x2"; mkdir -p "$WORK/x1" "$WORK/x2"
        tar -xzf "$WORK/first.pkg" -C "$WORK/x1"; tar -xzf "$SRV/exodus/pubtool/1.0.1/package" -C "$WORK/x2"
        check "with the same layout (only the version differs)" \
          'diff -r "$WORK/x1/pubtool-1.0.0/lib" "$WORK/x2/pubtool-1.0.1/lib" > /dev/null'

        V8="$WORK/v8"; "$AIML" venv create "$V8" > /dev/null 2>&1
        out=$(AIML_VENV="$V8" "$AIML" venv install pubtool --kontor "$URL" --version 1.0.0 2>&1); rc=$?
        check "and what was published installs from there (F68-64)" \
          '[ $rc -eq 0 ] && [ -x "$V8/bin/pubtool" ] && env -i "$V8/bin/pubtool" 2>&1 | grep -q "werkzeug laeuft"'
        [ $rc -eq 0 ] || echo "$out" | tail -3
    else
        echo "  skip publish (no git)"
    fi

    echo "── §9: asset packages ──"
    AV="$WORK/va"; "$AIML" venv create "$AV" > /dev/null 2>&1
    AP="$WORK/apkg/ui_icons"; mkdir -p "$AP/icons" "$AP/data"
    cp tests/_asset_fixtures/basic/resources/textures/hammer.png "$AP/icons/"
    printf '{"level": 7}\n' > "$AP/data/balance.json"
    GEN="$SRV/generic/ui_icons"
    apub() {  # apub <token> <version> [extra…] — publish $AP as ui_icons
        local tok="$1" ver="$2"; shift 2
        KONTOR_TOKEN="$tok" AIML_VENV="$AV" "$AIML" venv asset publish ui_icons --version "$ver" --path "$AP" --kontor "$URL" "$@" 2>&1
    }
    out=$(env -u KONTOR_TOKEN AIML_VENV="$AV" "$AIML" venv asset publish ui_icons --version 1.0.0 --path "$AP" --kontor "$URL" 2>&1); rc=$?
    check "asset publish without a token is refused before the network (F68-125)" '[ $rc -ne 0 ] && echo "$out" | grep -q KONTOR_TOKEN && [ ! -e "$GEN" ]'
    # one bad name at a time: refused, named, nothing sent (F68-122/124/125)
    refused() {  # refused <label> <needle> — publish must fail naming <needle>, store untouched
        out=$(apub stub-writer 1.0.0); rc=$?; needle="$2"
        check "publish refuses $1, naming it, nothing sent (F68-125)" \
          '[ $rc -ne 0 ] && echo "$out" | grep -qF -- "$needle" && [ ! -e "$GEN" ]'
    }
    cp "$AP/icons/hammer.png" "$AP/icons/Axe.png";           refused "an uppercase file name (F68-122)" "icons/Axe.png"; rm "$AP/icons/Axe.png"
    mkdir -p "$AP/sub-dir"; cp "$AP/icons/hammer.png" "$AP/sub-dir/saw.png"; refused "a '-' in a directory (F68-122)" "sub-dir"; rm -r "$AP/sub-dir"
    cp "$AP/icons/hammer.png" "$AP/icons/big__axe.png";      refused "a double underscore (F68-122)" "icons/big__axe.png"; rm "$AP/icons/big__axe.png"
    cp "$AP/icons/hammer.png" "$AP/icons/hammer.PNG";        refused "an uppercase extension (F68-122)" "icons/hammer.PNG"; rm "$AP/icons/hammer.PNG"
    echo x > "$AP/icons/notes.bak";                          refused "an extension that is no asset kind (F68-124)" "icons/notes.bak"; rm "$AP/icons/notes.bak"
    ln -s hammer.png "$AP/icons/link.png";                   refused "a symbolic link (F68-124)" "icons/link.png"; rm "$AP/icons/link.png"
    mkdir -p "$AP/other"; cp "$AP/icons/hammer.png" "$AP/other/hammer.jpg"
    refused "a stem twice in one kind (F68-123)" "other/hammer.jpg"
    check "and names the first one too (F68-123)" 'echo "$out" | grep -qF "icons/hammer.png"'
    rm -r "$AP/other"
    out=$(KONTOR_TOKEN=stub-writer AIML_VENV="$AV" "$AIML" venv asset publish Ui-Icons --version 1.0.0 --path "$AP" --kontor "$URL" 2>&1); rc=$?
    check "a package name that is no snake_case is refused (F68-122)" '[ $rc -ne 0 ] && echo "$out" | grep -q "Ui-Icons"'

    out=$(apub stub-writer 1.0.0); rc=$?
    check "asset publish puts <name>.tar.gz into kontor's generic store (F68-120/125)" \
      '[ $rc -eq 0 ] && [ -f "$GEN/1.0.0/ui_icons.tar.gz" ] && echo "$out" | grep -q "sha256:"'
    [ $rc -eq 0 ] || echo "$out" | tail -3
    check "with the X-Checksum-Sha256 of the bytes it sent (F68-125)" \
      '[ "$(cat "$GEN/1.0.0/ui_icons.tar.gz.sha256" 2>/dev/null)" = "$(sha256sum "$GEN/1.0.0/ui_icons.tar.gz" | cut -d" " -f1)" ]'
    check "the archive's root is the package, no wrapper directory (F68-120)" \
      'tar -tzf "$GEN/1.0.0/ui_icons.tar.gz" | grep -qx "icons/hammer.png" && tar -tzf "$GEN/1.0.0/ui_icons.tar.gz" | grep -qx "data/balance.json"'
    cp "$GEN/1.0.0/ui_icons.tar.gz" "$WORK/assets_first.tgz"
    out=$(apub stub-writer 1.0.0); rc=$?
    check "a version kontor has is not published again (F68-125)" '[ $rc -ne 0 ] && echo "$out" | grep -q "already"'
    out=$(apub stub-writer 1.0.0 --overwrite); rc=$?
    check "--overwrite replaces it, and the bytes are reproducible (F68-125)" \
      '[ $rc -eq 0 ] && echo "$out" | grep -q "^replaced" && cmp -s "$WORK/assets_first.tgz" "$GEN/1.0.0/ui_icons.tar.gz"'

    out=$(AIML_VENV="$AV" "$AIML" venv asset install ui_icons --kontor "$URL" --version 1.0.0 2>&1); rc=$?
    check "asset install from kontor lands in <venv>/assets/<name>/ (F68-121/126)" \
      '[ $rc -eq 0 ] && [ -f "$AV/assets/ui_icons/icons/hammer.png" ] && [ -f "$AV/assets/ui_icons/data/balance.json" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -3
    check "the record names source, version and digest (F68-126)" \
      'grep -q "\"source\": \"kontor:$URL\"" "$AV/lib/aiml/aiml.assets.json" && grep -q "\"version\": \"1.0.0\"" "$AV/lib/aiml/aiml.assets.json" && grep -q "sha256:$(sha256sum "$GEN/1.0.0/ui_icons.tar.gz" | cut -d" " -f1)" "$AV/lib/aiml/aiml.assets.json"'
    check "the blob was fetched into the cache, not into the venv (F68-126)" \
      '[ -f "$AV/__aiml_cache/venv_assets/ui_icons/1.0.0/ui_icons.tar.gz" ] && [ -z "$(find "$AV" -path "$AV/__aiml_cache" -prune -o -name "*.tar.gz" -print)" ]'
    out=$(AIML_VENV="$AV" "$AIML" venv asset install ui_icons --kontor "$URL" --version 1.0.0 2>&1); rc=$?
    check "the same digest again is a no-op (F68-126)" '[ $rc -eq 0 ] && echo "$out" | grep -q "installed already"'

    # The same shape for assets: the fix of 42f7f551 has no test, so it can go
    # again unnoticed.  In a venv of its OWN -- taking `lib/aiml` from $AV
    # would make one failure here report eleven times over.
    AVR="$WORK/vrelease_asset"
    "$AIML" venv create "$AVR" > /dev/null 2>&1
    rm -rf "$AVR/lib/aiml"
    out=$(AIML_VENV="$AVR" "$AIML" venv asset install ui_icons --kontor "$URL" --version 1.0.0 2>&1); rc=$?
    check "asset install into a venv without lib/aiml, as the release is unpacked (F68-126a)" \
      '[ $rc -eq 0 ] && [ -f "$AVR/assets/ui_icons/icons/hammer.png" ] && [ -f "$AVR/lib/aiml/aiml.assets.json" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -3

    # a program finds the package's assets by stem — no --asset-roots (F68-121/128)
    # for the project of that name (F68-121)
    mkdir -p "$WORK/aprog" "$WORK/elsewhere/much/deeper"
    printf '{"name": "ui_icons"}\n' > "$WORK/aprog/exodus.json"
    cat > "$WORK/aprog/useassets.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body:
      - decl: [tex, gl_texture, { call: [gl.tex, "hammer"] }]
      - if:
          condition: { eq: [tex, null] }
          then:
            - print: ["FAIL hammer"]
            - call: [sys.exit, 1]
      - decl: [cfg, string, { call: [io.read_asset, "balance"] }]
      - print: ["balance ${cfg}"]
      - return: 0
EOT
    out=$(cd "$WORK/aprog" && AIML_MEM_V3=1 "$AV/bin/aiml" useassets.aiml 2>&1); rc=$?
    check "the JIT finds a texture and a data asset of the package by stem (F68-121)" \
      '[ $rc -eq 0 ] && echo "$out" | grep -q "balance {\"level\": 7}"'
    [ $rc -eq 0 ] || echo "$out" | grep -v "no owner" | tail -3
    out=$(cd "$WORK/aprog" && AIML_MEM_V3=1 "$AV/bin/aiml" useassets.aiml -o "$WORK/aprog/useassets.o" 2>&1); rc=$?
    if [ $rc -eq 0 ] && g++ -o "$WORK/aprog/useassets" "$WORK/aprog/useassets.o" -L"$AV/lib" -laiml \
         "-Wl,-rpath,$AV/lib" -lpthread -ldl 2> "$WORK/alink.err"; then
        out=$(cd "$WORK/elsewhere/much/deeper" && "$WORK/aprog/useassets" 2>&1); rc=$?
        check "an AOT program finds them from another directory: absolute paths (F68-128)" \
          '[ $rc -eq 0 ] && echo "$out" | grep -q "balance {\"level\": 7}"'
        check "the object registers the package's files by absolute path (F68-128)" \
          'grep -qaF "$AV/assets/ui_icons/icons/hammer.png" "$WORK/aprog/useassets.o"'
        # F68-188: in a venv that moved, the files are that venv's
        mkdir -p "$WORK/umzug/assets"; cp -r "$AV/assets/ui_icons" "$WORK/umzug/assets/"
        bal=$(find "$WORK/umzug/assets/ui_icons" -name 'balance.*' | head -1); chmod u+w "$bal"; sed -i 's/7/8/' "$bal"
        out=$(cd "$WORK/elsewhere" && AIML_VENV="$WORK/umzug" "$WORK/aprog/useassets" 2>&1); rc=$?
        check "with AIML_VENV it takes the files of that venv (F68-188)" \
          '[ $rc -eq 0 ] && echo "$out" | grep -q "balance {\"level\": 8}"'
        out=$(cd "$WORK/elsewhere" && AIML_VENV="$WORK/elsewhere" "$WORK/aprog/useassets" 2>&1); rc=$?
        check "a venv without that package: the path it was compiled with" \
          '[ $rc -eq 0 ] && echo "$out" | grep -q "balance {\"level\": 7}"'
    else
        bad "compile/link the AOT asset program (rc=$rc)"; echo "$out" | tail -3; head -3 "$WORK/alink.err"
    fi
    mkdir -p "$WORK/aprog/own"; cp "$AP/icons/hammer.png" "$WORK/aprog/own/hammer.png"
    out=$(cd "$WORK/aprog" && AIML_MEM_V3=1 "$AV/bin/aiml" --asset-roots=own useassets.aiml 2>&1); rc=$?
    check "a stem in the project and in a package is the duplicate of spec/44_7 (F68-121)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "duplicate stem"'

    # F68-121: another project, or none, does not see the package
    printf '{"name": "other_game"}\n' > "$WORK/aprog/exodus.json"
    out=$(cd "$WORK/aprog" && AIML_MEM_V3=1 "$AV/bin/aiml" useassets.aiml 2>&1); rc=$?
    check "a project of another name does not see the package (F68-121)" '[ $rc -ne 0 ] && ! echo "$out" | grep -q "balance {"'
    out=$(cd "$WORK/aprog" && AIML_MEM_V3=1 "$AV/bin/aiml" --asset-roots=own useassets.aiml 2>&1); rc=$?
    check "…so its own stem of the same name is no duplicate (F68-121/123)" '! echo "$out" | grep -q "duplicate stem"'
    printf '{"name": "ui_icons"}\n' > "$WORK/aprog/aiml.tool.json"
    out=$(cd "$WORK/aprog" && AIML_MEM_V3=1 "$AV/bin/aiml" useassets.aiml 2>&1); rc=$?
    check "aiml.tool.json names the project before exodus.json (F68-121)" '[ $rc -eq 0 ] && echo "$out" | grep -q "balance {"'
    printf '{"name": "../assets/ui_icons"}\n' > "$WORK/aprog/aiml.tool.json"
    out=$(cd "$WORK/aprog" && AIML_MEM_V3=1 "$AV/bin/aiml" useassets.aiml 2>&1); rc=$?
    check "a name that is no package name finds none (F68-121)" '[ $rc -ne 0 ] && ! echo "$out" | grep -q "balance {"'
    rm "$WORK/aprog/aiml.tool.json" "$WORK/aprog/exodus.json"
    out=$(cd "$WORK/aprog" && AIML_MEM_V3=1 "$AV/bin/aiml" useassets.aiml 2>&1); rc=$?
    check "without a project name no package, said in one line (F68-121)" \
      '[ $rc -ne 0 ] && [ "$(echo "$out" | grep -c "no project name here")" = 1 ]'

    # a second package with a stem the installed one has: another project's, no clash
    AQ="$WORK/apkg/ui_more"; mkdir -p "$AQ/x"; cp "$AP/icons/hammer.png" "$AQ/x/hammer.png"
    out=$(KONTOR_TOKEN=stub-writer AIML_VENV="$AV" "$AIML" venv asset publish ui_more --version 1.0.0 --path "$AQ" --kontor "$URL" 2>&1); rc=$?
    check "a stem of another installed package is no reason to refuse publishing (F68-123/125)" \
      '[ $rc -eq 0 ] && [ -f "$SRV/generic/ui_more/1.0.0/ui_more.tar.gz" ]'
    tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -C "$AQ" -czf "$WORK/ui_more.tar.gz" x
    out=$(AIML_VENV="$AV" "$AIML" venv asset install ui_more --path "$WORK/ui_more.tar.gz" 2>&1); rc=$?
    check "…nor installing it: both lie in the venv side by side (F68-121/123)" \
      '[ $rc -eq 0 ] && [ -f "$AV/assets/ui_more/x/hammer.png" ] && [ -f "$AV/assets/ui_icons/icons/hammer.png" ]'
    out=$(AIML_VENV="$AV" "$AIML" venv asset remove ui_more 2>&1)

    # the update: 1.1.0 drops balance.json and brings golem.png
    rm "$AP/data/balance.json"; rmdir "$AP/data"; cp tests/_asset_fixtures/basic/resources/textures/golem.png "$AP/icons/"
    out=$(apub stub-writer 1.1.0); rc=$?
    out=$(AIML_VENV="$AV" "$AIML" venv asset install ui_icons --kontor "$URL" --version 1.1.0 2>&1); rc=$?
    check "another version is the update, no file of the old one left (F68-121/126)" \
      '[ $rc -eq 0 ] && [ -f "$AV/assets/ui_icons/icons/golem.png" ] && [ ! -e "$AV/assets/ui_icons/data" ] && grep -q "\"version\": \"1.1.0\"" "$AV/lib/aiml/aiml.assets.json"'
    [ $rc -eq 0 ] || echo "$out" | tail -3
    BADT="$WORK/badtree"; mkdir -p "$BADT/icons"; cp "$AP/icons/hammer.png" "$BADT/icons/Hammer.png"
    tar --sort=name --mtime=@0 -C "$BADT" -czf "$WORK/ui_icons_bad.tar.gz" icons
    out=$(AIML_VENV="$AV" "$AIML" venv asset install ui_icons --path "$WORK/ui_icons_bad.tar.gz" 2>&1); rc=$?
    check "a refused archive leaves the installed version in use (F68-122/126)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "icons/Hammer.png" && [ -f "$AV/assets/ui_icons/icons/golem.png" ] && grep -q "\"version\": \"1.1.0\"" "$AV/lib/aiml/aiml.assets.json" && [ -z "$(ls -A "$AV/assets" | grep -v "^ui_icons$")" ]'
    out=$(AIML_VENV="$AV" "$AIML" venv asset list 2>&1); rc=$?
    check "asset list names version, source and digest (F68-127)" \
      '[ $rc -eq 0 ] && echo "$out" | grep -q "ui_icons 1.1.0" && echo "$out" | grep -q "kontor:$URL" && echo "$out" | grep -q "sha256:"'
    out=$(AIML_VENV="$AV" "$AIML" venv asset remove ui_icons 2>&1); rc=$?
    check "asset remove takes the directory and the record (F68-127)" \
      '[ $rc -eq 0 ] && [ ! -e "$AV/assets/ui_icons" ] && ! grep -q ui_icons "$AV/lib/aiml/aiml.assets.json"'
    out=$(AIML_VENV="$AV" "$AIML" venv asset install ui_more --path "$WORK/ui_more.tar.gz" 2>&1); rc=$?
    check "ui_more installs from a local archive (F68-126)" \
      '[ $rc -eq 0 ] && [ -f "$AV/assets/ui_more/x/hammer.png" ] && grep -q "\"source\": \"path:$WORK/ui_more.tar.gz\"" "$AV/lib/aiml/aiml.assets.json"'

    # F68-126a: a venv unpacked straight from the release tarball has no lib/aiml/ (only
    # lib/aiml.version, lib/aiml-builtin/, lib/wasm32/) -- the way CI consumes the compiler.
    # Before the fix, asset install failed there ("cannot copy the package into <venv>: Success").
    RV="$WORK/vrel"; "$AIML" venv create "$RV" > /dev/null 2>&1
    rm -rf "$RV/lib/aiml"      # make the venv look tarball-unpacked
    check "a release-style venv has no lib/aiml/ (mirrors the tarball)" '[ ! -e "$RV/lib/aiml" ]'
    out=$(AIML_VENV="$RV" "$AIML" venv asset install ui_more --path "$WORK/ui_more.tar.gz" 2>&1); rc=$?
    check "asset install creates lib/aiml/ and succeeds on a tarball-unpacked venv (F68-126a)" \
      '[ $rc -eq 0 ] && [ -f "$RV/assets/ui_more/x/hammer.png" ] && [ -f "$RV/lib/aiml/aiml.assets.json" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -3

    echo "── §10: aiml venv update ──"
    # GitHub's release API, as files the stub serves (F68-130)
    RELD="$WORK/rel"; mkdir -p "$RELD" "$SRV/repos/Pymann/aiml" "$SRV/dl"
    mkrel() {  # mkrel <tag> [extra lib] — a release tarball as `aiml package` makes one
        local tag="$1" n="aiml-$1-linux-x86_64"
        rm -rf "$RELD/$n"; mkdir -p "$RELD/$n/bin" "$RELD/$n/lib/wasm32"
        cp "$AIML" "$RELD/$n/bin/aiml"
        cp "$(dirname "$AIML")/../libaiml/libaiml.so" "$RELD/$n/lib/libaiml.so"
        echo "$tag" > "$RELD/$n/lib/aiml.version"
        echo "bundled $tag" > "$RELD/$n/lib/libbundled.so.1"
        echo "wasm $tag" > "$RELD/$n/lib/wasm32/libaiml_wasm.a"
        mkdir -p "$RELD/$n/lib/aiml-builtin/ui_test"                 # F68-139
        echo "# ui_test of $tag" > "$RELD/$n/lib/aiml-builtin/ui_test/ui_test.aiml"
        [ -n "${2:-}" ] && echo "only $tag" > "$RELD/$n/lib/$2"
        mkdir -p "$SRV/dl/$tag"
        tar -C "$RELD" -czf "$SRV/dl/$tag/$n.tar.gz" "$n"
        (cd "$SRV/dl/$tag" && sha256sum "$n.tar.gz" > "$n.tar.gz.sha256")
    }
    mkrel v1.0.3.0; mkrel v1.0.10.0 libnew_only.so.1; mkrel v1.0.9.9; mkrel v2.0.0.2; mkrel v1.0.2.4
    echo "0000000000000000000000000000000000000000000000000000000000000000  aiml-v1.0.9.9-linux-x86_64.tar.gz" \
      > "$SRV/dl/v1.0.9.9/aiml-v1.0.9.9-linux-x86_64.tar.gz.sha256"
    asset() { printf '{"name":"%s","browser_download_url":"%s/dl/%s/%s"}' "$2" "$URL" "$1" "$2"; }
    rel() {  # rel <tag> <draft> <prerelease>
        local n="aiml-$1-linux-x86_64.tar.gz"
        printf '{"tag_name":"%s","draft":%s,"prerelease":%s,"assets":[%s,%s]}' "$1" "$2" "$3" \
          "$(asset "$1" "$n")" "$(asset "$1" "$n.sha256")"
    }
    printf '[%s,%s,%s,%s,%s,%s,{"tag_name":"git-abc1234","draft":false,"prerelease":false,"assets":[]}]\n' \
      "$(rel v2.0.0.2 false true)" "$(rel v1.0.11.0 true false)" "$(rel v1.0.10.0 false false)" \
      "$(rel v1.0.9.9 false false)" "$(rel v1.0.3.0 false false)" "$(rel v1.0.2.8 false false)" \
      > "$SRV/repos/Pymann/aiml/releases"
    export AIML_GITHUB_API="$URL"
    VU="$WORK/vu"; "$AIML" venv create "$VU" > /dev/null 2>&1
    echo "v1.0.2.8" > "$VU/lib/aiml.version"
    AIML_VENV="$VU" "$AIML" venv asset install ui_more --path "$WORK/ui_more.tar.gz" > /dev/null 2>&1
    # An entry somebody else put there must survive the update untouched.
    printf '{"packages": {\n  "keepme": {"path": "keepme", "sha256": "abc"}\n}}\n' > "$VU/lib/aiml/aiml.packages.json"
    cp "$VU/lib/aiml/aiml.packages.json" "$WORK/packages.before"
    out=$(AIML_VENV="$VU" "$AIML" venv update --check 2>&1); rc=$?
    check "--check names the newest release of the venv's major (F68-131/132)" \
      '[ $rc -eq 0 ] && echo "$out" | grep -q "v1.0.2.8 → v1.0.10.0" && [ ! -d "$VU/__aiml_cache/venv_update/v1.0.10.0" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -3
    out=$(AIML_VENV="$VU" "$AIML" venv update 2>&1); rc=$?
    check "update takes v1.0.10.0: no draft, no other major, 10 > 9 (F68-131)" \
      '[ $rc -eq 0 ] && [ "$(cat "$VU/lib/aiml.version")" = v1.0.10.0 ] && echo "$out" | grep -q "v1.0.2.8 → v1.0.10.0"'
    [ $rc -eq 0 ] || echo "$out" | tail -3
    check "bin/aiml, the runtime, the bundled and the wasm32 files are the release's (F68-133)" \
      'cmp -s "$RELD/aiml-v1.0.10.0-linux-x86_64/bin/aiml" "$VU/bin/aiml" && [ "$(cat "$VU/lib/libbundled.so.1")" = "bundled v1.0.10.0" ] && [ -f "$VU/lib/libnew_only.so.1" ] && [ "$(cat "$VU/lib/wasm32/libaiml_wasm.a")" = "wasm v1.0.10.0" ]'
    check "aiml --version says it (F68-117)" '"$VU/bin/aiml" --version | grep -q "v1.0.10.0"'
    check "the built-in libraries are the release's too (F68-139)" \
      '[ "$(cat "$VU/lib/aiml-builtin/ui_test/ui_test.aiml")" = "# ui_test of v1.0.10.0" ] && grep -q "\"ui_test\": {\"path\": \"../aiml-builtin/ui_test\", \"version\": \"v1.0.10.0\"}" "$VU/lib/aiml/aiml.packages.json"'
    check "the record names version, source, digest and files (F68-133)" \
      'grep -q "\"version\": \"v1.0.10.0\"" "$VU/lib/aiml/aiml.release.json" && grep -q "github:Pymann/aiml" "$VU/lib/aiml/aiml.release.json" && grep -q "sha256:" "$VU/lib/aiml/aiml.release.json" && grep -q "lib/libnew_only.so.1" "$VU/lib/aiml/aiml.release.json"'
    # Every entry of the table stays as it was; the release's built-in libraries are added
    # (F68-139) — one package per line, the trailing comma aside.
    entries_kept() { sed -n 's/^  \("[^"]*": {.*}\),\{0,1\}$/\1/p' "$1" | sort > "$1.entries"
                     sed -n 's/^  \("[^"]*": {.*}\),\{0,1\}$/\1/p' "$2" | sort > "$2.entries"
                     [ -s "$1.entries" ] && [ -z "$(comm -23 "$1.entries" "$2.entries")" ]; }
    check "the tables and the asset packages stay (F68-133)" \
      'entries_kept "$WORK/packages.before" "$VU/lib/aiml/aiml.packages.json" && [ -f "$VU/assets/ui_more/x/hammer.png" ] && grep -q ui_more "$VU/lib/aiml/aiml.assets.json"'
    check "the download stayed in the cache (F68-132)" \
      '[ -f "$VU/__aiml_cache/venv_update/v1.0.10.0/aiml-v1.0.10.0-linux-x86_64.tar.gz" ] && [ -z "$(find "$VU" -path "$VU/__aiml_cache" -prune -o -name "*.tar.gz" -print)" ]'
    out=$(AIML_VENV="$VU" "$AIML" venv update 2>&1); rc=$?
    check "again: up to date, nothing done (F68-131)" '[ $rc -eq 0 ] && echo "$out" | grep -q "up to date"'
    out=$(AIML_VENV="$VU" "$AIML" venv update --version v1.0.3.0 2>&1); rc=$?
    check "--version takes an older release back, the newer one's library goes (F68-131/133)" \
      '[ $rc -eq 0 ] && [ "$(cat "$VU/lib/aiml.version")" = v1.0.3.0 ] && [ ! -e "$VU/lib/libnew_only.so.1" ] && [ "$(cat "$VU/lib/libbundled.so.1")" = "bundled v1.0.3.0" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -3
    out=$(AIML_VENV="$VU" "$AIML" venv update --version v2.0.0.2 2>&1); rc=$?
    check "another major is refused: a new venv, not an update (F68-131)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "major" && [ "$(cat "$VU/lib/aiml.version")" = v1.0.3.0 ]'
    out=$(AIML_VENV="$VU" "$AIML" venv update --version v1.0.9.9 2>&1); rc=$?
    check "a wrong .sha256 is refused, both sums named, nothing changed (F68-132)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "0000000000000000" && [ "$(cat "$VU/lib/aiml.version")" = v1.0.3.0 ]'
    VB="$WORK/vb"; "$AIML" venv create "$VB" > /dev/null 2>&1; rm -f "$VB/lib/aiml.version"
    out=$(AIML_VENV="$VB" "$AIML" venv update 2>&1); rc=$?
    check "a venv without a released version is refused without --version (F68-131)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q -- "--version"'
    out=$(AIML_VENV="$VB" "$AIML" venv update --version v1.0.10.0 2>&1); rc=$?
    check "and --version takes it to a release (F68-131)" '[ $rc -eq 0 ] && [ "$(cat "$VB/lib/aiml.version")" = v1.0.10.0 ]'
    # kontor's generic store: the venv layout, no wrapper (F68-130/132)
    mkdir -p "$SRV/generic/aiml/v1.0.10.0" "$RELD/kv"
    cp -r "$RELD/aiml-v1.0.10.0-linux-x86_64/bin" "$RELD/aiml-v1.0.10.0-linux-x86_64/lib" "$RELD/kv/"
    echo "# aiml venv" > "$RELD/kv/env"
    tar -C "$RELD/kv" -czf "$SRV/generic/aiml/v1.0.10.0/aiml-x86_64-linux.tar.gz" bin lib env
    out=$(AIML_VENV="$VU" "$AIML" venv update --kontor "$URL" --version v1.0.10.0 2>&1); rc=$?
    check "an update from kontor's generic store (F68-130)" \
      '[ $rc -eq 0 ] && [ "$(cat "$VU/lib/aiml.version")" = v1.0.10.0 ] && grep -q "kontor:$URL" "$VU/lib/aiml/aiml.release.json" && [ -f "$VU/env" ] && head -1 "$VU/env" | grep -q "^# aiml venv —"'
    [ $rc -eq 0 ] || echo "$out" | tail -3
    unset AIML_GITHUB_API
    kill $STUB 2>/dev/null
fi

echo "── §17: a venv that is being changed cannot be used (F68-200…203) ──"
VL="$WORK/vl"; "$AIML" venv create "$VL" > /dev/null 2>&1
LP="$WORK/lockproj"; mkdir -p "$LP"
cat > "$LP/slow.aiml" <<'EOF'
- def:
    name: main
    return: i32
    body:
      - print: ["slow begins"]
      - call: [time.sleep_ms, 4000]
      - print: ["slow ends"]
      - return: 0
EOF
sed 's/4000/1/; s/slow/quick/' "$LP/slow.aiml" > "$LP/quick.aiml"
cat > "$LP/nested.aiml" <<EOF
- def:
    name: main
    return: i32
    body:
      - call: [time.sleep_ms, 3000]
      - decl: [argv, list<string>, ["$VL/bin/aiml", "$LP/quick.aiml"]]
      - decl: [child, process, { call: [sys.exe, argv, { capture: true }] }]
      - call: [child.wait]
      - print: ["nested child \${child.returncode} \${child.stderr_buffer}"]
      - return: 0
EOF
lx() { env -u AIML_VENV -u AIML_VENV_WAIT AIML_MEM_V3=1 "$@"; }
until_text() { for _ in $(seq 100); do grep -q "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done; return 1; }
lx "$VL/bin/aiml" "$LP/quick.aiml" > /dev/null 2>&1      # fills the cache, makes .lock/
check "a run makes .lock/ and says nothing" '[ -f "$VL/.lock/use" ] && [ -f "$VL/.lock/change" ]'

# being changed: an aiml that starts says so, waits, and goes on
flock -x "$VL/.lock/change" sleep 3 & HOLD=$!
sleep 0.5; t0=$(date +%s%N)
out=$(lx "$VL/bin/aiml" "$LP/quick.aiml" 2>&1); rc=$?; ms=$(( ($(date +%s%N) - t0) / 1000000 ))
check "while the venv is being changed an aiml says so and waits (F68-200)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -q "is being changed" && echo "$out" | grep -q "quick ends" && [ $ms -ge 1500 ]'
[ $rc -eq 0 ] || echo "$out" | tail -3
wait $HOLD

# one who changes and is killed leaves no lock
lx "$VL/bin/aiml" "$LP/slow.aiml" > /dev/null 2>&1 & SLOW=$!
for _ in $(seq 100); do flock -xn "$VL/.lock/use" true || break; sleep 0.1; done
AIML_MEM_V3=1 "$AIML" venv create "$VL" > "$WORK/killed.out" 2>&1 & KILLED=$!
until_text "$WORK/killed.out" "waiting for those"; flock -sn "$VL/.lock/change" true; held=$?
kill -KILL $KILLED; wait $KILLED 2>/dev/null
out=$(lx timeout 20 "$VL/bin/aiml" "$LP/quick.aiml" 2>&1); rc=$?
check "a change that is killed leaves the venv usable (F68-200)" \
  '[ $held -ne 0 ] && [ $rc -eq 0 ] && ! echo "$out" | grep -q "is being changed"'
wait $SLOW

# in use: who changes it names the process; at the end of its patience nothing is changed
lx "$VL/bin/aiml" "$LP/slow.aiml" > "$WORK/slow.out" 2>&1 & SLOW=$!
for _ in $(seq 100); do flock -xn "$VL/.lock/use" true || break; sleep 0.1; done
before=$(stat -c %i "$VL/lib/libaiml.so")
out=$(env -u AIML_VENV AIML_VENV_WAIT=0 "$AIML" venv create "$VL" 2>&1); rc=$?
check "in use: refused after \$AIML_VENV_WAIT, the process named, nothing changed (F68-203)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "is in use" && echo "$out" | grep -q "slow.aiml" && [ "$(stat -c %i "$VL/lib/libaiml.so")" = "$before" ]'
out=$(lx "$VL/bin/aiml" "$LP/quick.aiml" 2>&1); rc=$?
check "a refused change blocks nobody" '[ $rc -eq 0 ] && ! echo "$out" | grep -q "is being changed"'
out=$(lx "$AIML" venv create "$VL" 2>&1); rc=$?
check "a change waits for who uses the venv, then does it (F68-201)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -q "waiting for those who use" && [ "$(stat -c %i "$VL/lib/libaiml.so")" != "$before" ]'
wait $SLOW; check "and the running program ended in peace" 'grep -q "slow ends" "$WORK/slow.out"'

# a change waits for an aiml that starts another one: that one must pass
lx "$VL/bin/aiml" "$LP/nested.aiml" > "$WORK/nested.out" 2>&1 & NEST=$!
for _ in $(seq 100); do flock -xn "$VL/.lock/use" true || break; sleep 0.1; done
out=$(AIML_VENV_WAIT=60 lx timeout 60 "$AIML" venv create "$VL" 2>&1); rc=$?
wait $NEST
check "what a running aiml starts does not wait for the change behind it (F68-202)" \
  '[ $rc -eq 0 ] && grep -q "nested child 0" "$WORK/nested.out" && ! grep -q "is being changed" "$WORK/nested.out"'
[ $rc -eq 0 ] || { echo "$out" | tail -3; tail -3 "$WORK/nested.out"; }

# install builds with the venv's own aiml and changes the venv after it, all in one command
out=$(cd "$WORK" && lx "$VL/bin/aiml" venv list 2>&1); rc=$?
check "the note about the change is gone when it is done" '[ $rc -eq 0 ] && [ ! -s "$VL/.lock/change" ]'

[ $fail -eq 0 ] && echo "venv: PASS" || echo "venv: FAIL"
exit $fail
