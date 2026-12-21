#!/usr/bin/env bash
# run.sh — `aiml build` (spec/68 §7): an aiml project built from its exodus project file by the
# compiler itself, without exodus and without Python.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()   { echo "  ok   $1"; }
bad()  { echo "  FAIL $1"; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
runpath() { readelf -d "$1" 2>/dev/null | sed -n 's/.*(RUNPATH).*\[\(.*\)\]/\1/p'; }
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1

VENV="$WORK/v"
"$AIML" venv create "$VENV" > /dev/null 2>&1 || { echo "cannot make a venv"; exit 1; }
# No exodus and no Python on PATH: what the build needs is the venv and a linker.
CLEANPATH="$VENV/bin:$(dirname "$(command -v g++)")"
for p in /usr/bin /bin; do case ":$CLEANPATH:" in *":$p:"*) ;; *) CLEANPATH="$CLEANPATH:$p";; esac; done
NOPY="$WORK/nopy"; mkdir -p "$NOPY"
for t in python3 python exodus; do printf '#!/bin/sh\necho "%s must not run" >&2; exit 99\n' "$t" > "$NOPY/$t"; chmod +x "$NOPY/$t"; done
inv() { (cd "$1" && shift && env -i HOME="$WORK" AIML_CACHE="$AIML_CACHE" AIML_MEM_V3=1 \
          PATH="$NOPY:$CLEANPATH" AIML_VENV="$VENV" AIML="$VENV/bin/aiml" "$VENV/bin/aiml" build "$@" 2>&1); }

P="$WORK/proj"; mkdir -p "$P/lib" "$P/sub" "$P/hooks"
cat > "$P/lib/greet.aiml" <<'EOT'
- def:
    name: greet
    return: i32
    body:
      - print: ["aus dem modul"]
      - return: 7
EOT
cat > "$P/main.aiml" <<'EOT'
- import: "lib/greet.aiml"
- def:
    name: main
    return: i32
    body:
      - print: ["hallo build"]
      - return: { call: [greet] }
EOT
cat > "$P/sub/other.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body:
      - print: ["aus sub"]
      - return: 0
EOT
cat > "$P/offer.aiml" <<'EOT'
- def:
    name: offer_value
    return: i32
    body:
      - return: 5
EOT
cfg() {  # cfg <file> <name> <output_type> <source> [extra json, with leading comma]
local envj="${ENVJ:-}" aic="${AIC:-true}"
local cvj=""; [ -z "${CV:-}" ] || cvj=", \"version\": $CV"
[ -n "$envj" ] || envj='{ "AIML_MEM_V3": "1" }'
cat > "$1" <<EOT
{
    "\$schema": "exodus.project.config-1.0",
    "name": "$2", "version": "0.1.0",
    "output_type": "$3",
    "sources": ["$4"],
    "compiler": { "name": "\$AIML", "lang_standard": "17", "flags": []$cvj },
    "linker": { "name": "g++", "flags": ["-Wl,-rpath,\$ORIGIN/../lib"],
                "libraries": ["aiml", "pthread", "dl"],
                "library_paths": ["\$AIML_VENV/lib"] },
    "artifact_in_cwd": $aic, "optimization": "2", "debug": false, "jobs": 4,
    "env": $envj${5:-}
}
EOT
}
cfg "$P/exodus.json" hallo executable main.aiml
cfg "$P/exodus-lib.json" offer shared_lib offer.aiml
AIC=false cfg "$P/sub/exodus-other.json" other executable sub/other.aiml
printf '{ "name": "not a build file" }\n' > "$P/aiml.tool.json"

echo "── aiml build (spec/68 §7) ──"
out=$(inv "$P"); rc=$?
check "builds ./exodus.json without -c (F68-80)" '[ $rc -eq 0 ] && [ -x "$P/hallo" ]'
[ $rc -eq 0 ] || echo "$out" | tail -5
check "the program runs, the imported module is linked in (F68-83)" \
  'o=$("$P/hallo" 2>&1); r=$?; [ $r -eq 7 ] && echo "$o" | grep -q "hallo build" && echo "$o" | grep -q "aus dem modul"'
check "objects live in out/<name>/ (F68-83)" '[ -f "$P/out/hallo/main.o" ] && ls "$P/out/hallo/" | grep -q "_aiml.o"'
check "RUNPATH starts with \$ORIGIN/../lib (F68-84)" '[[ "$(runpath "$P/hallo")" == "\$ORIGIN/../lib"* ]]'
check "and the venv's lib follows as rpath entry (F68-84)" '[[ "$(runpath "$P/hallo")" == *"$VENV/lib"* ]]'
check "each command is printed (F68-86)" 'echo "$out" | grep -q "g++" && echo "$out" | grep -q "main.aiml"'
check "neither exodus nor Python ran" '! echo "$out" | grep -q "must not run"'

out=$(inv "$P" -c exodus-lib.json -c sub/exodus-other.json); rc=$?
check "-c twice builds both, in order (F68-80)" '[ $rc -eq 0 ] && [ -f "$P/liboffer.so" ] && [ -x "$P/out/other/other" ]'
[ $rc -eq 0 ] || echo "$out" | tail -5
check "shared_lib: lib<name>.so, a shared object (F68-84)" 'file "$P/liboffer.so" | grep -q "shared object"'
check "artifact_in_cwd false: the output stays in out/<name>/ (F68-84)" '[ ! -e "$P/other" ]'
check "a config in a subdirectory: paths from the working directory (F68-80)" '"$P/out/other/other" | grep -q "aus sub"'

rm -f "$P/hallo" "$P/liboffer.so"
out=$(inv "$P" --all); rc=$?
check "--all builds what carries the \$schema, nothing else (F68-80)" \
  '[ $rc -eq 0 ] && [ -x "$P/hallo" ] && [ -f "$P/liboffer.so" ] && ! echo "$out" | grep -q "aiml.tool.json"'

echo "── version pins: null is 'no pin', not an invalid pin (F68-115) ──"
# exodus writes compiler.version: null for an unpinned compiler; it must build,
# not be refused as "must be an object of eq/gt/ge/lt/le".
CV=null cfg "$P/exodus-nullpin.json" nullpin executable main.aiml
out=$(inv "$P" -c exodus-nullpin.json); rc=$?
check "compiler.version: null builds (F68-115)" '[ $rc -eq 0 ] && [ -x "$P/nullpin" ]'
[ $rc -eq 0 ] || echo "$out" | tail -5
cfg "$P/exodus-nulldep.json" nulldep executable main.aiml ', "dependencies": [{ "name": "libfoo", "version": null }]'
out=$(inv "$P" -c exodus-nulldep.json); rc=$?
check "a dependency with version: null is skipped, not refused (F68-115)" '[ $rc -eq 0 ] && [ -x "$P/nulldep" ]'
[ $rc -eq 0 ] || echo "$out" | tail -5

echo "── stale objects, env, placeholders ──"
touch "$P/out/hallo/stale_aiml.o"
out=$(inv "$P"); rc=$?
check "an object no source imports is removed (F68-83/196)" '[ $rc -eq 0 ] && [ ! -e "$P/out/hallo/stale_aiml.o" ]'

echo "── per-unit build: each import its own compile, incremental (F68-196) ──"
U="$WORK/units"; mkdir -p "$U/lib"
cat > "$U/lib/farbe.aiml" <<'EOT'
# static-check: relaxed
- enum:
    name: Farbe
    values:
      - rot: 1
      - gruen: 2
      - blau: 3
- def:
    name: farbe_rot
    return: i32
    body: [ { return: Farbe.rot } ]
EOT
cat > "$U/lib/mitte.aiml" <<'EOT'
# static-check: relaxed
- import: "lib/farbe.aiml"
- def:
    name: mitte
    return: i32
    body: [ { return: { +: [{ call: [farbe_rot] }, 10] } } ]
EOT
cat > "$U/main.aiml" <<'EOT'
# static-check: relaxed
- import: "lib/mitte.aiml"
- import: "lib/farbe.aiml"
- def:
    name: main
    return: i32
    body:
      - print: ["units"]
      - return: { +: [{ call: [mitte] }, Farbe.gruen] }
EOT
cfg "$U/exodus.json" units executable main.aiml
out=$(inv "$U"); rc=$?
check "a program of three files builds unit by unit and runs (F68-196)" \
  '[ $rc -eq 0 ] && "$U/units" > /dev/null; [ $? -eq 13 ]'
[ $rc -eq 0 ] || echo "$out" | tail -8
check "the entry lists its imports, each module compiles as a --unit (F68-196)" \
  'echo "$out" | grep -q "main.aiml -o $U/out/units/main.o --import-list=" && [ "$(echo "$out" | grep -c -- " --unit")" -eq 2 ]'
check "each unit has its object, .d and facts (F68-196)" \
  '[ -f "$U/out/units/lib_farbe_aiml.o" ] && [ -f "$U/out/units/lib_mitte_aiml.d" ] && [ -f "$U/out/units/lib_farbe_aiml.facts" ]'
check "the whole-build checks see every unit: one warning, for the member nobody uses (F68-196)" \
  '[ "$(echo "$out" | grep -c "is never referenced")" -eq 1 ] && echo "$out" | grep -q "Farbe.blau.* is never referenced"'
out=$(inv "$U"); rc=$?
check "nothing changed: nothing is compiled again (F68-196)" \
  '[ $rc -eq 0 ] && ! echo "$out" | grep -q -- " --unit" && echo "$out" | grep -q "main.aiml is up to date" && echo "$out" | grep -q "2 of 2 imported modules are up to date"'
sleep 1; printf '\n' >> "$U/lib/mitte.aiml"
out=$(inv "$U"); rc=$?
check "a changed module compiles again, with what imports it, and nothing else (F68-196)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -q "lib/mitte.aiml -o .* --unit" && ! echo "$out" | grep -q "lib/farbe.aiml -o" && echo "$out" | grep -q "main.aiml -o"'
check "and the program still runs (F68-196)" '"$U/units" > /dev/null; [ $? -eq 13 ]'
sleep 1; sed -i 's|- import: "lib/mitte.aiml"||; s|{ call: \[mitte\] }|11|' "$U/main.aiml"
out=$(inv "$U"); rc=$?
check "a module the entry no longer imports is neither compiled nor linked, its object removed (F68-196)" \
  '[ $rc -eq 0 ] && [ ! -e "$U/out/units/lib_mitte_aiml.o" ] && [ -f "$U/out/units/lib_farbe_aiml.o" ] && "$U/units" > /dev/null; [ $? -eq 13 ]'
[ $rc -eq 0 ] || echo "$out" | tail -8
ENVJ='{ "AIML_MEM_V3": "1", "AIML_PROBE": "$AIML_VENV" }' cfg "$P/exodus-env.json" envprobe executable main.aiml ', "post_linkage": "hooks/env.aiml"'
cat > "$P/hooks/env.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body:
      - decl: [vars, map<string:string>, { call: [sys.env] }]
      - decl: [seen, string, { call: [vars.get, "AIML_PROBE"] }]
      - call: [io.write_file, "envseen.txt", seen]
      - return: 0
EOT
out=$(inv "$P" -c exodus-env.json); rc=$?
check "env reaches the build, with \$AIML_VENV expanded (F68-85)" '[ $rc -eq 0 ] && [ "$(cat "$P/envseen.txt" 2>/dev/null)" = "$VENV" ]'
[ $rc -eq 0 ] || echo "$out" | tail -5
out=$(cd "$P" && env -i HOME="$WORK" PATH="$NOPY:/usr/bin:/bin" AIML_CACHE="$AIML_CACHE" "$AIML" build 2>&1); rc=$?
check "an unresolvable \$AIML_VENV ends the build, naming . <venv>/env (F68-85)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "env"'

echo "── hooks (F68-87) ──"
H="$WORK/hooked"; mkdir -p "$H/hooks"; cp -r "$P/lib" "$H/"
cat > "$H/main.aiml" <<'EOT'
- import: "gen/stamp.aiml"
- def:
    name: main
    return: i32
    body:
      - return: { call: [stamp] }
EOT
# hook <stage>: writes what it saw into hooks/<stage>.seen — its variables, and whether the
# object (main.o) and the linked output exist at that moment.
hook() {
cat > "$H/hooks/$1.aiml" <<EOT
- def:
    name: main
    return: i32
    body:
      - decl: [vars, map<string:string>, { call: [sys.env] }]
      - decl: [stage, string, { call: [vars.get, "AIML_BUILD_STAGE"] }]
      - decl: [name, string, { call: [vars.get, "AIML_BUILD_NAME"] }]
      - decl: [conf, string, { call: [vars.get, "AIML_BUILD_CONFIG"] }]
      - decl: [bdir, string, { call: [vars.get, "AIML_BUILD_DIR"] }]
      - decl: [outp, string, { call: [vars.get, "AIML_BUILD_OUTPUT"] }]
      - decl: [obj, string, "no-obj"]
      - if: { condition: { call: [io.exists, "\${bdir}/main.o"] }, then: [{ set: [obj, "obj"] }] }
      - decl: [linked, string, "no-out"]
      - if: { condition: { call: [io.exists, outp] }, then: [{ set: [linked, "out"] }] }
      - call: [io.write_file, "hooks/$1.seen", "\${stage}|\${name}|\${conf}|\${bdir}|\${outp}|\${obj}|\${linked}"]
$2
      - return: 0
EOT
}
hook pre_compilation '      - call: [io.mkdir_all, "gen"]
      - call: [io.write_file, "gen/stamp.aiml", "- def:\n    name: stamp\n    return: i32\n    body:\n      - return: 3\n"]'
hook pre_linkage ''
hook post_linkage ''
cfg "$H/exodus.json" hooked executable main.aiml \
  ', "pre_compilation": "hooks/pre_compilation.aiml", "pre_linkage": "hooks/pre_linkage.aiml", "post_linkage": "hooks/post_linkage.aiml"'
out=$(inv "$H"); rc=$?
check "the three hooks run and the build succeeds" '[ $rc -eq 0 ] && [ -x "$H/hooked" ]'
[ $rc -eq 0 ] || echo "$out" | tail -8
check "pre_compilation writes a file the compile sees" '"$H/hooked"; [ $? -eq 3 ]'
seen() { cat "$H/hooks/$1.seen" 2>/dev/null; }
check "pre_compilation: before any object, its variables set" \
  '[ "$(seen pre_compilation)" = "pre_compilation|hooked|exodus.json|$H/out/hooked|$H/hooked|no-obj|no-out" ]'
check "pre_linkage: after the compile, before the link" \
  '[ "$(seen pre_linkage)" = "pre_linkage|hooked|exodus.json|$H/out/hooked|$H/hooked|obj|no-out" ]'
check "post_linkage: after the link" \
  '[ "$(seen post_linkage)" = "post_linkage|hooked|exodus.json|$H/out/hooked|$H/hooked|obj|out" ]'
check "hooks ran with the JIT, not Python" '! echo "$out" | grep -q "must not run"'

cat > "$H/hooks/fails.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body:
      - call: [sys.exit, 4]
      - return: 4
EOT
cfg "$H/exodus-f.json" hookfail executable main.aiml ', "pre_linkage": "hooks/fails.aiml"'
out=$(inv "$H" -c exodus-f.json); rc=$?
check "a failing hook ends the build, naming hook and stage, no output" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "fails.aiml" && echo "$out" | grep -q "pre_linkage" && [ ! -e "$H/hookfail" ]'
cfg "$H/exodus-m.json" hookmiss executable main.aiml ', "pre_compilation": "hooks/nicht-da.aiml"'
out=$(inv "$H" -c exodus-m.json); rc=$?
check "a missing hook is an error, named" '[ $rc -ne 0 ] && echo "$out" | grep -q "nicht-da.aiml"'
echo 'def run(config): pass' > "$H/hooks/old.py"
cfg "$H/exodus-py.json" hookpy executable main.aiml ', "pre_compilation": "hooks/old.py"'
out=$(inv "$H" -c exodus-py.json); rc=$?
check "a .py hook is refused: port it to an .aiml hook" '[ $rc -ne 0 ] && echo "$out" | grep -q "\.aiml hook"'

echo "── wasm (F68-88, F68-89) ──"
W="$WORK/wasm"; mkdir -p "$W/assets" "$W/fakeem" "$W/rt"; cp "$P/main.aiml" "$W/"; cp -r "$P/lib" "$W/"
echo "shader" > "$W/assets/a.txt"
# A stand-in em++ (F68-88 links wasm with the C++ driver): names a version,
# writes down its arguments, leaves the three outputs.
cat > "$W/fakeem/em++" <<'EOT'
#!/bin/sh
if [ "$1" = "--version" ]; then echo "emcc (Emscripten gcc/clang-like replacement) ${FAKE_EM_VERSION:-6.0.12} (abc)"; exit 0; fi
printf '%s\n' "$@" > "$FAKE_EM_LOG"
out=""; prev=""
for a in "$@"; do [ "$prev" = "-o" ] && out="$a"; prev="$a"; done
b="${out%.html}"; : > "$out"; : > "$b.js"; : > "$b.wasm"
EOT
chmod +x "$W/fakeem/em++"
: > "$W/rt/libaiml_wasm.a"; echo "6.0.12" > "$W/rt/emsdk.version"
wcfg() {  # wcfg <file> <name> <source> [extra json, with leading comma]
cat > "$1" <<EOT
{
    "\$schema": "exodus.project.config-1.0",
    "name": "$2", "version": "0.1.0", "output_type": "wasm",
    "sources": ["$3"],
    "asset_directories": ["assets"],
    "compiler": { "name": "\$AIML" },
    "linker": { "flags": ["-fexceptions", "-sASYNCIFY=1", "-sALLOW_MEMORY_GROWTH=1", "-sENVIRONMENT=web,node"],
                "libraries": ["aiml_wasm"], "library_paths": ["$W/rt"] },
    "artifact_in_cwd": true,
    "env": { "AIML_MEM_V3": "1", "FAKE_EM_LOG": "$W/emcc.args" }${4:-}
}
EOT
}
wcfg "$W/exodus.json" probe main.aiml
winv() { (cd "$W" && env -i HOME="$WORK" AIML_CACHE="$AIML_CACHE" AIML_MEM_V3=1 FAKE_EM_VERSION="${FAKE_EM_VERSION:-6.0.12}" \
          PATH="$NOPY:$W/fakeem:$CLEANPATH" AIML_VENV="$VENV" AIML="$VENV/bin/aiml" "$VENV/bin/aiml" build "$@" 2>&1); }
out=$(winv); rc=$?
check "output_type wasm builds with em++ from PATH (F68-88)" '[ $rc -eq 0 ] && [ -f "$W/probe.html" ]'
[ $rc -eq 0 ] || echo "$out" | tail -5
check "the compile targets wasm32 with a main (F68-88)" 'echo "$out" | grep -q "main.aiml -o $W/out/probe/main.ll .*--target wasm32 --emit-main"'
check "the module and its import are linked as .ll (F68-88)" \
  'grep -qx "$W/out/probe/main.ll" "$W/emcc.args" && grep -q "_aiml\.ll$" "$W/emcc.args" && ! grep -q "\.o$" "$W/emcc.args"'
check "assets become --preload-file (F68-88)" 'grep -qx -- "--preload-file=assets" "$W/emcc.args"'
# F68-128: only the package named like the project is preloaded, from the venv
mkdir -p "$VENV/assets/probe/icons" "$VENV/assets/other_game/icons"
echo '{"a": 1}' > "$VENV/assets/probe/icons/pa.json"; echo '{"a": 2}' > "$VENV/assets/other_game/icons/pa.json"
out=$(winv); rc=$?
check "the project's venv package is preloaded, another project's is not (F68-128)" \
  '[ $rc -eq 0 ] && grep -qx -- "--preload-file=$VENV/assets/probe@$VENV/assets/probe" "$W/emcc.args" && ! grep -q other_game "$W/emcc.args"'
[ $rc -eq 0 ] || echo "$out" | tail -5
wcfg "$W/exodus-sub.json" sub_client main.aiml
out=$(winv -c exodus-sub.json); rc=$?
check "another configuration belongs to the project of exodus.json, not to its own name (F68-121)" \
  '[ $rc -eq 0 ] && grep -qx -- "--preload-file=$VENV/assets/probe@$VENV/assets/probe" "$W/emcc.args"'
rm -r "$VENV/assets"
out=$(winv); rc=$?
check "no package of the project: nothing from the venv (F68-128)" '[ $rc -eq 0 ] && ! grep -q "$VENV/assets" "$W/emcc.args"'
check "flags, -L and -l as given, no rpath (F68-88)" \
  'grep -qx -- "-sASYNCIFY=1" "$W/emcc.args" && grep -qx -- "-L$W/rt" "$W/emcc.args" && grep -qx -- "-laiml_wasm" "$W/emcc.args" && ! grep -q rpath "$W/emcc.args"'
out=$(FAKE_EM_VERSION=4.0.1 winv); rc=$?
check "an emcc of another emsdk than the runtime's is refused, both named (F68-89)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "6.0.12" && echo "$out" | grep -q "4.0.1"'
printf 'int x;\n' > "$W/x.c"; cc -c "$W/x.c" -o "$W/x.o" 2>/dev/null
wcfg "$W/exodus-o.json" probe_o x.o
out=$(winv -c exodus-o.json); rc=$?
check "a native object in a wasm build is refused (F68-88)" '[ $rc -ne 0 ] && echo "$out" | grep -q "native object"'
# The real thing where the CI has an emsdk and the wasm32 runtime (tools/run_wasm_test.sh's places).
# The emsdk of the checkout's build: exodus' cache of the active venv (F68-2), else the checkout's.
EXO="${EXODUS_CACHE:-${AIML_VENV:+$AIML_VENV/__exodus_cache}}"; [ -d "${EXO:-}" ] || EXO="$ROOT/__exodus_cache"
EMDIR=$(ls -d "$EXO"/git/emsdk/*/upstream/emscripten 2>/dev/null | head -1)
NODE=$(ls "$EXO"/git/emsdk/*/node/*/bin/node 2>/dev/null | head -1)
RTW="$ROOT/out/aiml_wasm/aiml_wasm"
if [ -n "$EMDIR" ] && [ -n "$NODE" ] && [ -f "$RTW/libaiml_wasm.a" ]; then
    R2="$WORK/wasmreal"; mkdir -p "$R2/assets" "$R2/rt"; cp "$P/main.aiml" "$R2/"; cp -r "$P/lib" "$R2/"; : > "$R2/assets/a.txt"
    cp "$RTW/libaiml_wasm.a" "$R2/rt/"
    W="$R2" wcfg "$R2/exodus.json" real main.aiml
    # No $NOPY here: emcc itself is a Python program.  That aiml build runs no
    # Python is what the fake-emcc checks above already show.
    out=$(cd "$R2" && env -i HOME="$WORK" AIML_CACHE="$AIML_CACHE" AIML_MEM_V3=1 EM_CONFIG="${EMDIR%/upstream/emscripten}/.emscripten" \
          PATH="$EMDIR:$(dirname "$NODE"):$CLEANPATH" AIML_VENV="$VENV" AIML="$VENV/bin/aiml" "$VENV/bin/aiml" build 2>&1); rc=$?
    check "with a real emsdk: real.html, real.js, real.wasm (F68-88)" '[ $rc -eq 0 ] && [ -f "$R2/real.js" ] && [ -f "$R2/real.wasm" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -8
    o=$(cd "$R2" && "$NODE" real.js 2>&1); r=$?
    check "and node runs it: the module's line and its exit code" '[ $r -eq 7 ] && echo "$o" | grep -q "hallo build" && echo "$o" | grep -q "aus dem modul"'
else
    echo "  skip a real wasm build (no emsdk in $EXO or no out/aiml_wasm)"
fi

echo "── refused (F68-82) ──"
R="$WORK/refuse"; mkdir -p "$R"; cp "$P/main.aiml" "$R/"; cp -r "$P/lib" "$R/"
refused() {  # refused <label> <needle> <extra json> [output_type] [source]
    cfg "$R/exodus-x.json" x "${4:-executable}" "${5:-main.aiml}" "$3"
    out=$(inv "$R" -c exodus-x.json); rc=$?; needle="$2"
    check "$1 is refused, named" '[ $rc -ne 0 ] && echo "$out" | grep -q -- "$needle"'
}
refused "conan_packages" "conan_packages" ', "conan_packages": [{ "name": "fmt", "version": "10", "arch": "x86_64" }]'
echo 'fn main() {}' > "$R/x.rs"
refused "a source that is neither aiml, an object nor C/C++" "x.rs" '' executable x.rs

echo "── C and C++ sources (§7.4) ──"
C="$WORK/cproj"; mkdir -p "$C/src/util" "$C/include"
cat > "$C/include/u.h" <<'EOT'
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
int u_twice(int x);
#ifdef __cplusplus
}
#endif
EOT
cat > "$C/src/util/u.c" <<'EOT'
#include "u.h"
int u_twice(int x) { return 2 * x; }
EOT
cat > "$C/src/main.cpp" <<'EOT'
#include <cstdio>
#include <string_view>
#include "u.h"
int main() {
    std::string_view g = GREETING;          // a define, and C++17 (string_view)
    std::printf("%s %d\n", g.data(), u_twice(LEVEL));
    return u_twice(LEVEL);
}
EOT
ccfg() {  # ccfg <file> <name> <output_type> <sources json> [extra json]
cat > "$1" <<EOT
{
    "\$schema": "exodus.project.config-1.0",
    "name": "$2", "version": "0.1.0", "output_type": "$3",
    "sources": $4,
    "search_paths": ["include"],
    "defines": { "GREETING": "\"servus\"", "LEVEL": "21" },
    "compiler": { "name": "gcc", "lang_standard": "17", "flags": ["-fPIC"] },
    "linker": { "name": "g++", "flags": [], "libraries": [], "library_paths": [] },
    "optimization": "1", "debug": false, "warnings": ["all"],
    "artifact_in_cwd": true${5:-}
}
EOT
}
ccfg "$C/exodus.json" capp executable '["src/**/*.cpp", "src/**/*.c"]'
out=$(inv "$C" -j 2); rc=$?
check "C and C++ sources build, ** reaching src/util (F68-81, F68-110)" '[ $rc -eq 0 ] && [ -x "$C/capp" ]'
[ $rc -eq 0 ] || echo "$out" | tail -8
check "the program runs with its define and the C function (F68-111)" 'o=$("$C/capp"); r=$?; [ $r -eq 42 ] && [ "$o" = "servus 42" ]'
check "the compile line is exodus' (F68-111)" \
  'echo "$out" | grep -q "gcc -fPIC -c $C/src/main.cpp -o $C/out/capp/src/main.o -MMD -MP -std=c++17 -O1 -Wall -Iinclude -DGREETING=\"servus\" -DLEVEL=21"'
check "a .c source gets -std=c17 (F68-111)" 'echo "$out" | grep -q "src/util/u.c .*-std=c17"'
check "objects and depfiles mirror the sources (F68-110)" '[ -f "$C/out/capp/src/util/u.o" ] && [ -f "$C/out/capp/src/main.d" ]'
out=$(inv "$C"); rc=$?
check "a second build compiles nothing (F68-112)" '[ $rc -eq 0 ] && ! echo "$out" | grep -q -- " -c " && [ "$(echo "$out" | grep -c "up to date")" -eq 2 ]'
sleep 1; touch "$C/include/u.h"
out=$(inv "$C"); rc=$?
check "a touched header compiles the source that includes it (F68-112)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -q -- "-c $C/src/main.cpp" && echo "$out" | grep -q -- "-c $C/src/util/u.c"'
sleep 1; touch "$C/src/util/u.c"
out=$(inv "$C"); rc=$?
check "a touched source compiles only itself (F68-112)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -q -- "-c $C/src/util/u.c" && ! echo "$out" | grep -q -- "-c $C/src/main.cpp"'
ccfg "$C/exodus-lib.json" ustat static_lib '["src/util/*.c"]' ', "artifact_in_cwd": false'
sed -i 's/"artifact_in_cwd": true, "artifact_in_cwd": false/"artifact_in_cwd": false/' "$C/exodus-lib.json"
sed -i 's/"name": "g++", "flags": \[\], "libraries"/"flags": [], "libraries"/' "$C/exodus-lib.json"
out=$(inv "$C" -c exodus-lib.json); rc=$?
check "static_lib: lib<name>.a by ar rcs (F68-113)" \
  '[ $rc -eq 0 ] && [ -f "$C/out/ustat/libustat.a" ] && ar t "$C/out/ustat/libustat.a" | grep -qx "u.o" && echo "$out" | grep -q "ar rcs"'
[ $rc -eq 0 ] || echo "$out" | tail -5
ccfg "$C/exodus-use.json" cuse executable '["src/main.cpp"]' ', "env": {}'
sed -i 's|"libraries": \[\], "library_paths": \[\]|"libraries": ["ustat"], "library_paths": ["out/ustat"]|' "$C/exodus-use.json"
out=$(inv "$C" -c exodus-use.json); rc=$?
check "the archive links into a program (F68-113)" '[ $rc -eq 0 ] && [ "$("$C/cuse")" = "servus 42" ]'
[ $rc -eq 0 ] || echo "$out" | tail -5
printf 'int broken(;\n' > "$C/src/util/bad.c"
out=$(inv "$C"); rc=$?
check "a failing C compile ends the build, naming the source (F68-112)" '[ $rc -ne 0 ] && echo "$out" | grep -q "bad.c"'
rm -f "$C/src/util/bad.c"

echo "── apt packages (§7.2) ──"
if command -v dpkg-deb >/dev/null && command -v python3 >/dev/null; then
    A="$WORK/apt"; DEBS="$WORK/debs"; mkdir -p "$A" "$DEBS"
    mkdeb() {  # mkdeb <name> <version> <dir with the files>
        mkdir -p "$3/DEBIAN"
        printf 'Package: %s\nVersion: %s\nArchitecture: amd64\nMaintainer: t <t@t>\nDescription: t\n' "$1" "$2" > "$3/DEBIAN/control"
        dpkg-deb --root-owner-group --build "$3" "$DEBS/$1_${2#*:}_amd64.deb" > /dev/null
    }
    RT="$WORK/pk_rt"; DV="$WORK/pk_dev"; mkdir -p "$RT/usr/lib/x86_64-linux-gnu" "$DV/usr/include" "$DV/usr/lib/x86_64-linux-gnu"
    printf 'int fakez(int x) { return x + 1; }\n' > "$WORK/fz.c"
    cc -shared -fPIC -Wl,-soname,libfakez.so.1 "$WORK/fz.c" -o "$RT/usr/lib/x86_64-linux-gnu/libfakez.so.1"
    printf 'int fakez(int x);\n' > "$DV/usr/include/fakez.h"
    ln -s libfakez.so.1 "$DV/usr/lib/x86_64-linux-gnu/libfakez.so"
    mkdeb libfakez1 1:2.0-1 "$RT"; mkdeb libfakez-dev 1:2.0-1 "$DV"
    D_RT=$(sha256sum "$DEBS/libfakez1_2.0-1_amd64.deb" | cut -d' ' -f1)
    D_DV=$(sha256sum "$DEBS/libfakez-dev_2.0-1_amd64.deb" | cut -d' ' -f1)
    PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
    # The archive server writes every request's Authorization header down: KONTOR_TOKEN must
    # never reach a host that is not kontor (spec/68 F68-63).
    cat > "$WORK/hdrsrv.py" <<'PYEOF'
import http.server, sys
class H(http.server.SimpleHTTPRequestHandler):
    def do_GET(self):
        with open(sys.argv[2], "a") as f:
            f.write("%s auth=%s\n" % (self.path, self.headers.get("Authorization", "")))
        super().do_GET()
    def log_message(self, *a):
        pass
http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
PYEOF
    (cd "$DEBS" && exec python3 "$WORK/hdrsrv.py" "$PORT" "$WORK/hdr.log" > /dev/null 2>&1) & SRV=$!
    for _ in $(seq 50); do (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null && break; sleep 0.1; done
    printf '#include <stdio.h>\n#include "fakez.h"\nint main(void) { printf("fakez %%d\\n", fakez(40)); return fakez(40); }\n' > "$A/main.c"
    PL='__exodus_cache/apt/libfakez1/amd64/1:2.0-1/payload/usr/lib/x86_64-linux-gnu'
    PD='__exodus_cache/apt/libfakez-dev/amd64/1:2.0-1/payload'
    acfg() {  # acfg <file> <name> <runtime digest>
    cat > "$1" <<EOT
{
    "\$schema": "exodus.project.config-1.0",
    "name": "$2", "version": "0.1.0", "output_type": "executable",
    "sources": ["main.c"],
    "apt_packages": [
        { "name": "libfakez1", "version": "1:2.0-1", "arch": "amd64", "required": true, "digest": "$3" },
        { "name": "libfakez-dev", "version": "1:2.0-1", "arch": "amd64", "required": true, "digest": "$D_DV" },
        { "name": "libnichtda", "version": "9", "arch": "amd64", "required": false }
    ],
    "search_paths": ["$PD/usr/include"],
    "compiler": { "name": "cc", "flags": [] },
    "linker": { "name": "cc", "flags": [], "libraries": ["fakez"],
                "library_paths": ["$PD/usr/lib/x86_64-linux-gnu", "$PL"] },
    "artifact_in_cwd": true
}
EOT
    }
    acfg "$A/exodus.json" aptprobe "$D_RT"
    ainv() { (cd "$A" && env -i HOME="$WORK" AIML_CACHE="$AIML_CACHE" AIML_DEB_URL="http://127.0.0.1:$PORT" KONTOR_TOKEN=leak-probe \
              PATH="$NOPY:$CLEANPATH" AIML_VENV="$VENV" AIML="$VENV/bin/aiml" "$VENV/bin/aiml" build "$@" 2>&1); }
    out=$(ainv); rc=$?
    check "the pinned packages are fetched and the program links against them (F68-100a)" '[ $rc -eq 0 ] && [ -x "$A/aptprobe" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -8
    check "the archive was asked, and KONTOR_TOKEN did not go along (F68-63)" \
      '[ -s "$WORK/hdr.log" ] && ! grep -q "leak-probe" "$WORK/hdr.log"'
    check "the venv's aiml keeps exodus' cache in the venv, not in the project (F68-2)" \
      '[ -d "$VENV/__exodus_cache/apt/libfakez1" ] && [ ! -e "$A/__exodus_cache" ]'
    check "exodus' layout: _download/<deb> and payload/ (F68-100)" \
      '[ -f "$VENV/__exodus_cache/apt/libfakez1/amd64/1:2.0-1/_download/libfakez1_2.0-1_amd64.deb" ] && [ -f "$VENV/$PL/libfakez.so.1" ]'
    check "the program runs, the library found through the RUNPATH (F68-102)" 'o=$("$A/aptprobe"); r=$?; [ $r -eq 41 ] && [ "$o" = "fakez 41" ]'
    check "a colon path goes through <cache>/rpath/ with %3a (F68-102)" \
      'rp=$(runpath "$A/aptprobe"); [[ "$rp" == *"/rpath/apt/libfakez1/amd64/1%3a2.0-1/"* ]] && [[ "$rp" != *"1:2.0-1"* ]]'
    check "the -dev link points into the runtime payload (F68-100d)" \
      '[ "$(readlink "$VENV/$PD/usr/lib/x86_64-linux-gnu/libfakez.so")" = "$VENV/$PL/libfakez.so.1" ]'
    check "an optional package that is not there is skipped, named (F68-100c)" 'echo "$out" | grep -q "libnichtda"'
    check "the configuration is not written (F68-100b)" '! grep -q "\"digest\": \"\"" "$A/exodus.json" && grep -c digest "$A/exodus.json" | grep -qx 2'
    kill $SRV 2>/dev/null; wait $SRV 2>/dev/null
    rm -f "$A/aptprobe"
    out=$(ainv); rc=$?
    check "a cached package is not fetched again (F68-100)" '[ $rc -eq 0 ] && [ -x "$A/aptprobe" ]'
    (cd "$DEBS" && exec python3 "$WORK/hdrsrv.py" "$PORT" "$WORK/hdr.log" > /dev/null 2>&1) & SRV=$!
    for _ in $(seq 50); do (exec 3<>"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null && break; sleep 0.1; done
    rm -rf "$VENV/__exodus_cache/apt/libfakez1"
    acfg "$A/exodus-bad.json" aptbad "0000000000000000000000000000000000000000000000000000000000000000"
    out=$(ainv -c exodus-bad.json); rc=$?
    check "a wrong digest ends the build naming both sums, nothing unpacked (F68-100b)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "$D_RT" && echo "$out" | grep -q "0000000000000000" && [ ! -d "$VENV/__exodus_cache/apt/libfakez1/amd64/1:2.0-1/payload" ]'
    sed -i 's/"required": false/"required": true/' "$A/exodus-bad.json"
    sed -i "s/0000000000000000000000000000000000000000000000000000000000000000/$D_RT/" "$A/exodus-bad.json"
    out=$(ainv -c exodus-bad.json); rc=$?
    check "a required package that is nowhere ends the build, named (F68-100c)" '[ $rc -ne 0 ] && echo "$out" | grep -q "libnichtda"'
    kill $SRV 2>/dev/null; wait $SRV 2>/dev/null
    # exodus' cache holds entries whose .deb is not the pinned one: a failed fetch leaves them
    sed -i "s/$D_RT/1111111111111111111111111111111111111111111111111111111111111111/" "$A/exodus.json"
    out=$(ainv); rc=$?
    check "a cached entry that is not the pinned one survives a failed fetch (F68-100b)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "left as it was" && [ -f "$VENV/$PL/libfakez.so.1" ] && [ -z "$(ls -A "$VENV/__exodus_cache/apt/libfakez1/amd64" | grep fetch)" ]'
else
    echo "  skip apt packages (no dpkg-deb or no python3 for the archive server)"
fi

echo "── git packages (§7.3) ──"
if command -v git >/dev/null; then
    G="$WORK/gitproj"; REPO="$WORK/gitrepo"; mkdir -p "$G" "$REPO/inc"
    printf '#define GITVAL 33\n' > "$REPO/inc/gitlib.h"
    (cd "$REPO" && git init -q && git add . && git -c user.name=t -c user.email=t@t commit -qm one && git tag v1) || true
    SHA=$(git -C "$REPO" rev-parse HEAD)
    printf '#include "gitlib.h"\nint main(void) { return GITVAL; }\n' > "$G/main.c"
    gcfg() {
    cat > "$G/exodus.json" <<EOT
{
    "\$schema": "exodus.project.config-1.0",
    "name": "gitprobe", "version": "0.1.0", "output_type": "executable",
    "sources": ["main.c"],
    "git_packages": [{ "name": "gl", "repo": "file://$REPO", "ref": "v1", "digest": "$1",
                       "setup_commands": [["sh", "-c", "echo ran >> setup.count"]] }],
    "search_paths": ["__exodus_cache/git/gl/current/inc"],
    "compiler": { "name": "cc", "flags": [] },
    "linker": { "name": "cc", "flags": [], "libraries": [], "library_paths": [] },
    "artifact_in_cwd": true
}
EOT
    }
    gcfg "$SHA"
    out=$(inv "$G"); rc=$?
    check "a git package is cloned at its pinned commit and its header used (F68-105)" \
      '[ $rc -eq 0 ] && "$G/gitprobe"; [ $? -eq 33 ] && [ -f "$VENV/__exodus_cache/git/gl/$SHA/inc/gitlib.h" ]'
    [ $rc -eq 0 ] || echo "$out" | tail -8
    check "current names the commit directory (F68-107)" '[ "$(readlink "$VENV/__exodus_cache/git/gl/current")" = "$SHA" ]'
    out=$(inv "$G"); rc=$?
    check "setup_commands ran once, not again in the next build (F68-106)" \
      '[ $rc -eq 0 ] && [ "$(wc -l < "$VENV/__exodus_cache/git/gl/$SHA/setup.count")" -eq 1 ]'
    # A package's own sources (aiml's wasm32 runtime takes yaml-cpp this way): fetched before
    # they are looked up, compiled below out/, and a pattern that matches nothing is an error.
    GS="$WORK/gitsrc"; mkdir -p "$GS" "$REPO/lib/deep"
    printf 'int gitsrc(void) { return 34; }\n' > "$REPO/lib/deep/gitsrc.c"
    (cd "$REPO" && git add . && git -c user.name=t -c user.email=t@t commit -qm two && git tag v2) || true
    SHA2=$(git -C "$REPO" rev-parse HEAD)
    printf 'int gitsrc(void);\nint main(void) { return gitsrc(); }\n' > "$GS/main.c"
    sed -e "s|\"main.c\"|\"main.c\", \"__exodus_cache/git/gl2/current/lib/**/*.c\"|" -e 's/"name": "gl"/"name": "gl2"/' \
        -e 's/"v1"/"v2"/' -e "s/$SHA/$SHA2/" -e 's/gitprobe/gitsrc/' "$G/exodus.json" > "$GS/exodus.json"
    out=$(inv "$GS"); rc=$?
    check "a git package's sources are compiled, in the first build already (F68-101)" \
      '[ $rc -eq 0 ] && "$GS/gitsrc"; [ $? -eq 34 ]'
    [ $rc -eq 0 ] || echo "$out" | tail -8
    check "their objects lie in out/, not in the cache (F68-101)" \
      '[ -n "$(find "$GS/out" -name gitsrc.o)" ] && [ -z "$(find "$VENV/__exodus_cache/git/gl2/" -name "*.o")" ]'
    sed -i 's|/lib/\*\*/|/nichts/**/|' "$GS/exodus.json"
    out=$(inv "$GS"); rc=$?
    check "a pattern in the cache that matches nothing is an error, named (F68-81)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "nichts/\*\*/\*.c.*matches nothing"'
    gcfg "1111111111111111111111111111111111111111"
    out=$(inv "$G"); rc=$?
    check "a pinned commit that does not exist ends the build, named (F68-105)" '[ $rc -ne 0 ] && echo "$out" | grep -q "1111111111"'
else
    echo "  skip git packages (no git)"
fi

echo "── failures ──"
F="$WORK/broken"; mkdir -p "$F"
printf -- '- def:\n    name: main\n    return: i32\n    body:\n      - return: { call: [nicht_da] }\n' > "$F/main.aiml"
cfg "$F/exodus.json" broken executable main.aiml
out=$(inv "$F"); rc=$?
check "a compile error ends the build, naming the configuration (F68-86)" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "exodus.json" && [ ! -e "$F/broken" ]'
cp "$P/main.aiml" "$F/"; cp -r "$P/lib" "$F/"
cfg "$F/exodus.json" broken executable main.aiml
sed -i 's/"name": "g++"/"name": "kein-linker-da"/' "$F/exodus.json"
out=$(inv "$F"); rc=$?
check "a missing linker is named (F68-84)" '[ $rc -ne 0 ] && echo "$out" | grep -q "kein-linker-da"'
out=$(inv "$WORK"); rc=$?
check "no exodus.json: refused, named" '[ $rc -ne 0 ] && echo "$out" | grep -q "exodus.json"'

# ── §7.5 version pins (F68-114…F68-118) ──────────────────────────────────────────
echo "── version pins (spec/68 §7.2) ──"
REL="$WORK/rel"; mkdir -p "$REL/bin" "$REL/lib"
cp "$VENV/bin/aiml" "$REL/bin/aiml"; cp "$VENV/lib/libaiml.so" "$REL/lib/libaiml.so"
printf 'v1.0.2.7\n' > "$REL/lib/aiml.version"
VR="$WORK/vr"; "$REL/bin/aiml" venv create "$VR" > /dev/null 2>&1
check "aiml.version next to the runtime comes along into the venv (F68-117)" \
  'cmp -s "$REL/lib/aiml.version" "$VR/lib/aiml.version"'
check "aiml --version names the release (F68-117)" '[ "$("$VR/bin/aiml" --version)" = "aiml v1.0.2.7" ]'
check "a build-tree compiler says it is unreleased (F68-117)" '"$AIML" --version | grep -q "unreleased"'
invr() { (cd "$1" && shift && env -i HOME="$WORK" AIML_CACHE="$AIML_CACHE" AIML_MEM_V3=1 \
          PATH="$NOPY:$VR/bin:${CLEANPATH#*:}" AIML_VENV="$VR" AIML="$VR/bin/aiml" "$VR/bin/aiml" build "$@" 2>&1); }
V="$WORK/pins"; mkdir -p "$V"; cp "$P/main.aiml" "$V/"; cp -r "$P/lib" "$V/"
pin() {  # pin <compiler.version json> [dependencies json]
    CV="$1" cfg "$V/exodus.json" pinned executable main.aiml ", \"dependencies\": ${2:-[]}"
}
pin '{ "ge": "1.0.2.7", "lt": "1.1" }'
out=$(invr "$V"); rc=$?
check "a pin that admits the compiler builds without a line (F68-118)" \
  '[ $rc -eq 0 ] && [ -x "$V/pinned" ] && ! echo "$out" | grep -q "version-mismatch"'
pin '{ "eq": "1.0.2.7" }'
out=$(invr "$V"); rc=$?
check "eq: v1.0.2.7 equals 1.0.2.7 (F68-116)" '[ $rc -eq 0 ] && ! echo "$out" | grep -q "version-mismatch"'
pin '{ "gt": "1.0.2.7" }'
out=$(invr "$V"); rc=$?
check "a pin that excludes it: one mismatch line, the build goes on, rc 0 (F68-118)" \
  '[ $rc -eq 0 ] && [ -x "$V/pinned" ] && [ "$(echo "$out" | grep -c "^aiml: version-mismatch compiler aiml v1.0.2.7 not in {gt 1.0.2.7} (exodus.json)")" -eq 1 ]'
pin '{ "lt": "1.0.10" }'
out=$(invr "$V"); rc=$?
check "numeric, not text: 1.0.2.7 is below 1.0.10 (F68-116)" '[ $rc -eq 0 ] && ! echo "$out" | grep -q "version-mismatch"'
pin '{ "ge": "1.0.2.7" }'
out=$(inv "$V"); rc=$?
check "a compiler without aiml.version mismatches every pin (F68-117)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -q "version-mismatch compiler aiml none not in {ge 1.0.2.7}.*not a released compiler"'
pin '{ "ge": "1.0" }' '[ { "name": "ufo", "version": { "eq": "0.1.0" } } ]'
out=$(invr "$V"); rc=$?
check "a dependency that is not installed is a mismatch with that reason (F68-118)" \
  '[ $rc -eq 0 ] && echo "$out" | grep -q "version-mismatch dependency ufo none not in {eq 0.1.0}.*not installed"'
printf '{"tools": {\n  "ufo": {"source": "x", "commit": "", "version": "0.1.0", "files": []}\n}}\n' > "$VR/lib/aiml/aiml.installed.json"
out=$(invr "$V"); rc=$?
check "an installed dependency inside the pin: no line (F68-118)" '[ $rc -eq 0 ] && ! echo "$out" | grep -q "version-mismatch"'
rm -f "$VR/lib/aiml/aiml.installed.json"
for bad in '"1.0.2.7"' '{ "eq": "1.0", "lt": "2" }' '{ "gte": "1.0" }' '{ "gt": "2", "lt": "1" }' '{ "ge": "1.0", "lt": "1.0" }' '{ "eq": "1.0-rc1" }' '{}'; do
    pin "$bad"
    out=$(invr "$V"); rc=$?
    check "refused, naming the pin: $bad (F68-115/F68-116)" \
      '[ $rc -ne 0 ] && echo "$out" | grep -q "version pin of compiler aiml"'
done

echo "── cdb: compile_commands.json for the C/C++ TUs (spec/68 §13) ──"
CDB="$WORK/cdbproj"; mkdir -p "$CDB/src" "$CDB/include"
printf 'int a() { return 1; }\n' > "$CDB/src/a.cpp"
printf 'int b(void) { return 2; }\n' > "$CDB/src/b.c"
cat > "$CDB/main.aiml" <<'EOT'
- def:
    name: main
    return: i32
    body: [ { return: 0 } ]
EOT
cat > "$CDB/exodus.json" <<EOT
{ "\$schema": "exodus.project.config-1.0",
  "name": "cdbproj", "version": "0.1.0", "output_type": "executable",
  "sources": ["src/a.cpp", "src/b.c", "main.aiml"],
  "search_paths": ["include"], "defines": { "FOO": "1" },
  "compiler": { "name": "g++", "lang_standard": "17", "flags": [] },
  "linker": { "name": "g++", "flags": [] }, "optimization": "2", "debug": false }
EOT
# cdb neither builds nor needs exodus/Python — the forbidding PATH proves it.
out=$(cd "$CDB" && env -i HOME="$WORK" PATH="$NOPY:$CLEANPATH" AIML_CACHE="$AIML_CACHE" \
        AIML_VENV="$VENV" "$VENV/bin/aiml" venv cdb 2>&1); rc=$?
check "cdb writes compile_commands.json (F68-159)" '[ $rc -eq 0 ] && [ -f "$CDB/compile_commands.json" ]'
[ $rc -eq 0 ] || echo "$out" | tail -5
check "it is valid JSON" 'python3 -c "import json; json.load(open(\"$CDB/compile_commands.json\"))"'
check "one entry per C/C++ TU, the .aiml excluded (F68-159)" \
  'python3 -c "import json,os; d=json.load(open(\"$CDB/compile_commands.json\")); fs=sorted(os.path.basename(e[\"file\"]) for e in d); assert fs==[\"a.cpp\",\"b.c\"], fs"'
check "arguments carry the search path and the define (F68-159)" \
  'python3 -c "import json; d=json.load(open(\"$CDB/compile_commands.json\")); a=d[0][\"arguments\"]; assert any(x.startswith(\"-I\") for x in a); assert \"-DFOO=1\" in a; assert \"g++\" in a[0]"'
check "each entry names its file and output object (F68-159)" \
  'python3 -c "import json; d=json.load(open(\"$CDB/compile_commands.json\")); assert all(e.get(\"directory\") and e.get(\"file\") and e.get(\"output\") for e in d)"'
check "cdb did not build (no objects) and ran neither exodus nor Python" \
  '[ ! -e "$CDB/out/cdbproj/src/a.o" ] && ! echo "$out" | grep -q "must not run"'

[ $fail -eq 0 ] && echo "build: PASS" || echo "build: FAIL"
exit $fail
