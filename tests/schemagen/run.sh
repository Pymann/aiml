#!/usr/bin/env bash
# run.sh — schema→model generator (spec/77). `schemed_model` in a build config runs the bundled
# generator as an implicit pre_compilation hook, emitting one aiml `- model:` file per type under
# <out>/<stem>/ plus a barrel <out>/<stem>.aiml the program imports. Covers scalars, arrays,
# nested objects, $ref/$defs, allOf (merge), additionalProperties (map), enum (→ base type).
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
SCHEMAGEN="$ROOT/lib/hooks/schemagen.aiml"   # point the build at the in-repo generator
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

cat > "$P/schemas/company.json" <<'EOT'
{
  "title": "Company",
  "type": "object",
  "$defs": {
    "Address":    { "type": "object", "properties": { "city": { "type": "string" }, "zip": { "type": "string" } } },
    "Timestamps": { "type": "object", "properties": { "created": { "type": "integer" }, "updated": { "type": "integer" } } }
  },
  "allOf": [ { "$ref": "#/$defs/Timestamps" } ],
  "properties": {
    "name":         { "type": "string" },
    "headquarters": { "$ref": "#/$defs/Address" },
    "branches":     { "type": "array", "items": { "$ref": "#/$defs/Address" } },
    "founder":      { "type": "object", "properties": { "full_name": { "type": "string" }, "age": { "type": "integer" } } },
    "tier":         { "type": "string", "enum": ["bronze", "silver", "gold"] },
    "metrics":      { "type": "object", "additionalProperties": { "type": "number" } }
  }
}
EOT

cat > "$P/main.aiml" <<'EOT'
# static-check: off
# (A project of 3+ files makes `main` instantiate a cross-file class, spec/21 §6.2 — generated
#  types are data `model`s, not classes, so a model-only entry opts out of that composition lint.)
- import: "generated/user.aiml"
- import: "generated/company.aiml"
- def:
    name: main
    return: i32
    body:
      - decl: [usr, User]
      - set: [usr.name, "Ada"]
      - set: [usr.age, 36]
      - set: [usr.active, true]
      - call: [usr.tags.push, "xy"]
      - decl: [user_ser, string, { call: [sys.serialize, usr] }]
      - decl: [uback, User, { call: [sys.deserialize, user_ser, "User"] }]
      - if: { condition: { neq: [uback.name, "Ada"] }, then: [{ print: ["FAIL user.name"] }, { return: 1 }] }
      - if: { condition: { neq: [uback.age, 36] },    then: [{ print: ["FAIL user.age"] },  { return: 1 }] }
      - decl: [comp, Company]
      - set: [comp.name, "Acme"]
      - set: [comp.created, 100]
      - set: [comp.tier, "gold"]
      - set: [comp.headquarters.city, "Berlin"]
      - set: [comp.founder.full_name, "Grace"]
      - set: [comp.founder.age, 42]
      - call: [comp.metrics.additional.set, "rev", 9.5]
      - decl: [comp_ser, string, { call: [sys.serialize, comp] }]
      - decl: [cback, Company, { call: [sys.deserialize, comp_ser, "Company"] }]
      - if: { condition: { neq: [cback.name, "Acme"] },                 then: [{ print: ["FAIL company.name"] }, { return: 1 }] }
      - if: { condition: { neq: [cback.created, 100] },                 then: [{ print: ["FAIL company.created(allOf)"] }, { return: 1 }] }
      - if: { condition: { neq: [cback.headquarters.city, "Berlin"] },  then: [{ print: ["FAIL company.hq(nested $ref)"] }, { return: 1 }] }
      - if: { condition: { neq: [cback.founder.full_name, "Grace"] },   then: [{ print: ["FAIL company.founder(inline nested)"] }, { return: 1 }] }
      - if: { condition: { neq: [cback.tier, "gold"] },                 then: [{ print: ["FAIL company.tier(enum)"] }, { return: 1 }] }
      - print: ["schemagen-slice2-ok"]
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
    "schemed_model": ["schemas/user.json", "schemas/company.json"]
}
EOT

echo "── schemed_model: generator runs as a pre_compilation step (spec/77) ──"
out=$(inv "$P"); rc=$?
check "build succeeds and the binary links (F77)" '[ $rc -eq 0 ] && [ -x "$P/schemagen_demo" ]'
[ $rc -eq 0 ] || echo "$out" | tail -15

echo "── split layout: one file per type + a barrel the program imports ──"
check "user barrel generated/user.aiml imports user/User.aiml" \
  'grep -q "user/User.aiml" "$P/generated/user.aiml"'
check "user model file has the scalar + array fields" \
  'grep -q "name: User" "$P/generated/user/User.aiml" && grep -q -- "- \[age, i64\]" "$P/generated/user/User.aiml" && grep -q -- "- \[tags, list<string>\]" "$P/generated/user/User.aiml"'
check "company barrel imports Company + Address + nested + metrics types" \
  'grep -q "company/Company.aiml" "$P/generated/company.aiml" && grep -q "company/Address.aiml" "$P/generated/company.aiml" && grep -q "company/CompanyFounder.aiml" "$P/generated/company.aiml" && grep -q "company/CompanyMetrics.aiml" "$P/generated/company.aiml"'
check "\$ref → own type/file (Address with city/zip)" \
  'grep -q "name: Address" "$P/generated/company/Address.aiml" && grep -q -- "- \[city, string\]" "$P/generated/company/Address.aiml"'
check "Company references \$ref + nested + array<\$ref> + enum→base" \
  'grep -q -- "- \[headquarters, Address\]" "$P/generated/company/Company.aiml" && grep -q -- "- \[branches, list<Address>\]" "$P/generated/company/Company.aiml" && grep -q -- "- \[founder, CompanyFounder\]" "$P/generated/company/Company.aiml" && grep -q -- "- \[tier, string\]" "$P/generated/company/Company.aiml"'
check "allOf merged Timestamps fields into Company" \
  'grep -q -- "- \[created, i64\]" "$P/generated/company/Company.aiml" && grep -q -- "- \[updated, i64\]" "$P/generated/company/Company.aiml"'
check "additionalProperties → map<string:f64> field" \
  'grep -q -- "- \[additional, map<string:f64>\]" "$P/generated/company/CompanyMetrics.aiml"'
check "Company imports its referenced sibling types" \
  'grep -q "import: \"Address.aiml\"" "$P/generated/company/Company.aiml" && grep -q "import: \"CompanyFounder.aiml\"" "$P/generated/company/Company.aiml"'
check "the program runs and both models round-trip via sys.serialize" \
  'o=$("$P/schemagen_demo" 2>&1); r=$?; [ $r -eq 0 ] && echo "$o" | grep -q "schemagen-slice2-ok"'
[ $rc -eq 0 ] && { "$P/schemagen_demo" >/dev/null 2>&1 || echo "$("$P/schemagen_demo" 2>&1 | tail -3)"; }

echo "── aiml build gen-hooks: regenerate standalone, no compile ──"
rm -rf "$P/generated"
out=$(inv "$P" gen-hooks); rc=$?
check "gen-hooks regenerates the barrels + type files without building" \
  '[ $rc -eq 0 ] && [ -f "$P/generated/company/Company.aiml" ] && [ -f "$P/generated/user.aiml" ]'
[ $rc -eq 0 ] || echo "$out" | tail -8

echo "── unsupported construct aborts with a clear message ──"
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
check "oneOf aborts the build with a non-zero exit and names the type union" \
  '[ $rc -ne 0 ] && echo "$out" | grep -qi "type union"'

[ $fail -eq 0 ] && echo "schemagen: all checks passed" || echo "schemagen: FAILURES above"
exit $fail
