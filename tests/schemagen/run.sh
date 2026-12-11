#!/usr/bin/env bash
# run.sh — schema→model generator (spec/77): `schemed_model` in a build config runs the bundled
# generator as an implicit pre_compilation hook, which emits an aiml `- model:` file that the main
# imports. Slice 1: a flat top-level object with scalar + scalar-array properties.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
SCHEMAGEN="$ROOT/lib/hooks/schemagen.aiml"   # slice 1: point the build at the in-repo generator
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()   { echo "  ok   $1"; }
bad()  { echo "  FAIL $1"; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1

VENV="$WORK/v"
"$AIML" venv "$VENV" > /dev/null 2>&1 || { echo "cannot make a venv"; exit 1; }
CLEANPATH="$VENV/bin:$(dirname "$(command -v g++)")"
for p in /usr/bin /bin; do case ":$CLEANPATH:" in *":$p:"*) ;; *) CLEANPATH="$CLEANPATH:$p";; esac; done
inv() { (cd "$1" && shift && env -i HOME="$WORK" AIML_CACHE="$AIML_CACHE" AIML_MEM_V3=1 \
          PATH="$CLEANPATH" AIML_VENV="$VENV" AIML="$VENV/bin/aiml" \
          AIML_SCHEMAGEN="$SCHEMAGEN" "$VENV/bin/aiml" build "$@" 2>&1); }

P="$WORK/proj"; mkdir -p "$P/schemas"

cat > "$P/schemas/user.json" <<'EOT'
{
  "title": "User",
  "type": "object",
  "properties": {
    "name":   { "type": "string" },
    "age":    { "type": "integer" },
    "score":  { "type": "number" },
    "active": { "type": "boolean" },
    "tags":   { "type": "array", "items": { "type": "string" } }
  }
}
EOT

cat > "$P/main.aiml" <<'EOT'
- import: "generated/user.aiml"
- def:
    name: main
    return: i32
    body:
      - decl: [usr, User]
      - set: [usr.name, "Ada"]
      - set: [usr.age, 36]
      - set: [usr.active, true]
      - call: [usr.tags.push, "xy"]
      - decl: [ser, string, { call: [sys.serialize, usr] }]
      - decl: [back, User, { call: [sys.deserialize, ser, "User"] }]
      - if: { condition: { neq: [back.name, "Ada"] }, then: [{ print: ["FAIL name"] }, { return: 1 }] }
      - if: { condition: { neq: [back.age, 36] },     then: [{ print: ["FAIL age"] },  { return: 1 }] }
      - if: { condition: { neq: [back.active, true] },then: [{ print: ["FAIL active"] },{ return: 1 }] }
      - print: ["schemagen-roundtrip-ok"]
      - return: 0
EOT

cat > "$P/exodus.json" <<'EOT'
{
    "$schema": "exodus.project.config-1.0",
    "name": "schemagen_demo", "version": "0.1.0",
    "output_type": "executable",
    "sources": ["main.aiml"],
    "compiler": { "name": "$AIML", "lang_standard": "17", "flags": [] },
    "linker": { "name": "g++", "flags": ["-Wl,-rpath,$ORIGIN/../lib"],
                "libraries": ["aiml", "pthread", "dl"],
                "library_paths": ["$AIML_VENV/lib"] },
    "artifact_in_cwd": true, "optimization": "2", "debug": false, "jobs": 4,
    "env": { "AIML_MEM_V3": "1" },
    "schemed_model": ["schemas/user.json"]
}
EOT

echo "── schemed_model: generator runs as a pre_compilation step (spec/77) ──"
out=$(inv "$P"); rc=$?
check "build succeeds, schemed_model generates and the binary links (F77)" \
  '[ $rc -eq 0 ] && [ -x "$P/schemagen_demo" ]'
[ $rc -eq 0 ] || echo "$out" | tail -8
check "the generator wrote generated/user.aiml" '[ -f "$P/generated/user.aiml" ]'
check "the model is named from the schema title" 'grep -q "name: User" "$P/generated/user.aiml"'
check "integer → i64, number → f64, boolean → bool, array → list<string>" \
  'grep -q -- "- \[age, i64\]" "$P/generated/user.aiml" && grep -q -- "- \[score, f64\]" "$P/generated/user.aiml" && grep -q -- "- \[active, bool\]" "$P/generated/user.aiml" && grep -q -- "- \[tags, list<string>\]" "$P/generated/user.aiml"'
check "the generator reports what it wrote" 'echo "$out" | grep -q "schemagen: wrote"'
check "the program runs and the generated model round-trips via sys.serialize" \
  'o=$("$P/schemagen_demo" 2>&1); r=$?; [ $r -eq 0 ] && echo "$o" | grep -q "schemagen-roundtrip-ok"'

echo "── aiml build gen-hooks: regenerate standalone, no compile (spec/77) ──"
rm -f "$P/generated/user.aiml"
out=$(inv "$P" gen-hooks); rc=$?
check "gen-hooks regenerates the model without building" \
  '[ $rc -eq 0 ] && [ -f "$P/generated/user.aiml" ] && grep -q "name: User" "$P/generated/user.aiml"'
[ $rc -eq 0 ] || echo "$out" | tail -8

echo "── unsupported construct aborts with a clear message (slice 1) ──"
cat > "$P/schemas/bad.json" <<'EOT'
{ "title": "Bad", "type": "object", "properties": { "kind": { "oneOf": [ { "type": "string" }, { "type": "integer" } ] } } }
EOT
cat > "$P/exodus-bad.json" <<'EOT'
{
    "$schema": "exodus.project.config-1.0",
    "name": "schemagen_bad", "version": "0.1.0", "output_type": "executable",
    "sources": ["main.aiml"],
    "compiler": { "name": "$AIML", "lang_standard": "17", "flags": [] },
    "linker": { "name": "g++", "libraries": ["aiml", "pthread", "dl"], "library_paths": ["$AIML_VENV/lib"] },
    "artifact_in_cwd": true, "env": { "AIML_MEM_V3": "1" },
    "schemed_model": [ { "file": "schemas/bad.json" } ]
}
EOT
out=$(inv "$P" -c exodus-bad.json); rc=$?
check "oneOf aborts the build with a non-zero exit and names the limitation" \
  '[ $rc -ne 0 ] && echo "$out" | grep -qi "not supported"'

[ $fail -eq 0 ] && echo "schemagen: all checks passed" || echo "schemagen: FAILURES above"
exit $fail
