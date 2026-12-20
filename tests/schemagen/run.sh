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
"$AIML" venv create "$VENV" > /dev/null 2>&1 || { echo "cannot make a venv"; exit 1; }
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
      - call: [comp.metrics.set, "rev", 9.5]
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
check "company barrel imports Company + Address + nested types" \
  'grep -q "company/Company.aiml" "$P/generated/company.aiml" && grep -q "company/Address.aiml" "$P/generated/company.aiml" && grep -q "company/CompanyFounder.aiml" "$P/generated/company.aiml"'
check "\$ref → own type/file (Address with city/zip)" \
  'grep -q "name: Address" "$P/generated/company/Address.aiml" && grep -q -- "- \[city, string\]" "$P/generated/company/Address.aiml"'
check "Company references \$ref + nested + array<\$ref> + enum→base" \
  'grep -q -- "- \[headquarters, Address\]" "$P/generated/company/Company.aiml" && grep -q -- "- \[branches, list<Address>\]" "$P/generated/company/Company.aiml" && grep -q -- "- \[founder, CompanyFounder\]" "$P/generated/company/Company.aiml" && grep -q -- "- \[tier, string\]" "$P/generated/company/Company.aiml"'
check "allOf merged Timestamps fields into Company" \
  'grep -q -- "- \[created, i64\]" "$P/generated/company/Company.aiml" && grep -q -- "- \[updated, i64\]" "$P/generated/company/Company.aiml"'
check "an object of only additionalProperties is the map itself (map<string:f64>)" \
  'grep -q -- "- \[metrics, map<string:f64>\]" "$P/generated/company/Company.aiml" && [ ! -f "$P/generated/company/CompanyMetrics.aiml" ]'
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

echo "── oneOf / anyOf → type union (spec/78) ──"
U="$WORK/uproj"; mkdir -p "$U/schemas"
cat > "$U/schemas/pet.json" <<'EOT'
{
  "title": "Pet",
  "type": "object",
  "$defs": {
    "Cat": { "type": "object", "properties": { "meow_volume": { "type": "integer" } } },
    "Dog": { "type": "object", "properties": { "bark_volume": { "type": "integer" } } }
  },
  "properties": {
    "name":     { "type": "string" },
    "familiar": { "oneOf": [ { "$ref": "#/$defs/Cat" }, { "$ref": "#/$defs/Dog" } ] }
  }
}
EOT
cat > "$U/main.aiml" <<'EOT'
# static-check: off
- import: "generated/pet.aiml"
- def:
    name: main
    return: i32
    body:
      - decl: [pet, Pet]
      - set: [pet.name, "Luna"]
      # construct the union field with {new: Variant}; the box is tagged from the static type
      - set: [pet.familiar, { new: Cat, meow_volume: 7 }]
      - if: { condition: { neq: [{ call: [pet.familiar.is, Cat] }, 1] },                       then: [{ print: ["FAIL is Cat"] },      { return: 1 }] }
      - if: { condition: { eq:  [{ call: [pet.familiar.is, Dog] }, 1] },                       then: [{ print: ["FAIL not Dog"] },     { return: 1 }] }
      - if: { condition: { neq: [{ call: [pet.familiar.type_of] }, PetFamiliarKind.Cat] },     then: [{ print: ["FAIL type_of Cat"] }, { return: 1 }] }
      # rebind to the other variant (drops the old box, re-tags)
      - set: [pet.familiar, { new: Dog, bark_volume: 9 }]
      - if: { condition: { neq: [{ call: [pet.familiar.type_of] }, PetFamiliarKind.Dog] },     then: [{ print: ["FAIL type_of Dog"] }, { return: 1 }] }
      - if: { condition: { neq: [{ call: [pet.familiar.is, Dog] }, 1] },                       then: [{ print: ["FAIL is Dog"] },      { return: 1 }] }
      - print: ["pet-union-ok"]
      - return: 0
EOT
cat > "$U/exodus.json" <<'EOT'
{
    "$schema": "exodus.project.config-1.0",
    "name": "pet_union", "version": "0.1.0", "output_type": "executable",
    "sources": ["main.aiml"],
    "compiler": { "name": "$AIML", "lang_standard": "17", "flags": [] },
    "linker": { "name": "g++", "flags": ["-Wl,-rpath,$ORIGIN/../lib"],
                "libraries": ["aiml", "pthread", "dl"], "library_paths": ["$AIML_VENV/lib"] },
    "artifact_in_cwd": true, "optimization": "2", "debug": false, "jobs": 4,
    "env": { "AIML_MEM_V3": "1" },
    "schemed_model": ["schemas/pet.json"]
}
EOT
out=$(inv "$U"); rc=$?
check "oneOf builds: variant files + discriminator enum + union + ptr<Union> field" \
  '[ $rc -eq 0 ] && grep -q -- "- union: { name: PetFamiliar, type_enum: PetFamiliarKind, types: \[ Cat, Dog \] }" "$U/generated/pet/PetFamiliar.aiml" && grep -q -- "- \[familiar, ptr<PetFamiliar>\]" "$U/generated/pet/Pet.aiml"'
[ $rc -eq 0 ] || echo "$out" | tail -12
check "the discriminator enum lists one bare-name member per variant (F78-1)" \
  'grep -q -- "- enum: { name: PetFamiliarKind, values: \[ Cat, Dog \] }" "$U/generated/pet/PetFamiliar.aiml"'
check "each variant becomes its own type/file, imported by the union file" \
  '[ -f "$U/generated/pet/Cat.aiml" ] && [ -f "$U/generated/pet/Dog.aiml" ] && grep -q "import: \"Cat.aiml\"" "$U/generated/pet/PetFamiliar.aiml"'
check "the program runs: construct / is / type_of / rebind on the union field" \
  'o=$("$U/pet_union" 2>&1); r=$?; [ $r -eq 0 ] && echo "$o" | grep -q "pet-union-ok"'

echo "── a scalar oneOf still aborts (scalars can't be union members, F78-8) ──"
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
check "a scalar oneOf aborts the build with a non-zero exit and names the F78-8 rule" \
  '[ $rc -ne 0 ] && echo "$out" | grep -qi "union members"'

echo "── foreign API schemas: pointer into an OpenAPI doc, nullable anyOf, alias, merge mode ──"
A="$WORK/aproj"; mkdir -p "$A/schemas"
cat > "$A/schemas/api.json" <<'EOT'
{
  "openapi": "3.1.0",
  "components": { "schemas": {
    "Usage": { "type": "object", "properties": {
      "type": { "type": "string", "enum": ["usd", "generations"] },
      "usd":  { "anyOf": [ { "type": "number" }, { "type": "null" } ] } } },
    "Corners": { "type": "object", "properties": {
      "NW": { "type": "string", "enum": ["lower", "upper"] },
      "SE": { "type": "string", "enum": ["lower", "upper"] } } },
    "Tile": { "type": "object", "properties": {
      "id":        { "type": "string" },
      "corners":   { "$ref": "#/components/schemas/Corners" },
      "size":      { "type": "object", "additionalProperties": { "type": "integer" } },
      "note":      { "type": ["string", "null"] },
      "params":    { "type": "object", "additionalProperties": true },
      "anything":  { },
      "extra-key": { "type": "integer" },
      "to":        { "$ref": "#/components/schemas/Corners" } } },
    "TileSet": { "type": "object", "properties": {
      "usage": { "anyOf": [ { "$ref": "#/components/schemas/Usage" }, { "type": "null" } ] },
      "tiles": { "type": "array", "items": { "$ref": "#/components/schemas/Tile" } },
      "model": { "anyOf": [ { "type": "string" }, { "type": "string", "enum": ["a-1", "b-2"] } ] } } },
    "Unused": { "type": "object", "properties": { "never": { "type": "string" } } }
  } }
}
EOT
cat > "$A/schemas/msg.json" <<'EOT'
{
  "title": "Reply",
  "type": "object",
  "$defs": {
    "TextBlock":  { "type": "object", "properties": { "type": { "const": "text", "type": "string" }, "text": { "type": "string" }, "data": { "type": "string" } } },
    "ToolBlock":  { "type": "object", "properties": { "type": { "const": "tool", "type": "string" }, "name": { "type": "string" }, "input": { "type": "object", "additionalProperties": true }, "data": { "type": "integer" } } },
    "Block":      { "oneOf": [ { "$ref": "#/$defs/TextBlock" }, { "$ref": "#/$defs/ToolBlock" } ] }
  },
  "properties": {
    "content": { "type": "array", "items": { "$ref": "#/$defs/Block" } },
    "first":   { "anyOf": [ { "$ref": "#/$defs/TextBlock" }, { "$ref": "#/$defs/ToolBlock" }, { "type": "null" } ] }
  }
}
EOT
cat > "$A/main.aiml" <<'EOT'
# static-check: off
- import: "generated/api.aiml"
- import: "generated/msg.aiml"
- def:
    name: main
    return: i32
    body:
      # foreign JSON as an API sends it: short keys, nulls, unknown free-form values
      - decl: [src, string, "{\"usage\":{\"type\":\"usd\",\"usd\":0.5},\"model\":\"a-1\",\"tiles\":[{\"id\":\"t7\",\"corners\":{\"NW\":\"upper\",\"SE\":\"lower\"},\"size\":{\"width\":32},\"note\":null,\"params\":{\"x\":[1,{\"y\":2}]},\"anything\":[true],\"extra-key\":4}]}"]
      - decl: [tset, TileSet, { call: [sys.deserialize, src, "TileSet"] }]
      - decl: [tile, Tile, { at: [tset.tiles, 0] }]
      - if: { condition: { neq: [tile.id_key, "t7"] },          then: [{ print: ["FAIL alias id"] },       { return: 1 }] }
      - if: { condition: { neq: [tile.corners.nw_key, "upper"] }, then: [{ print: ["FAIL alias NW"] },     { return: 1 }] }
      - if: { condition: { neq: [tile.extra_key, 4] },           then: [{ print: ["FAIL alias extra-key"] }, { return: 1 }] }
      - if: { condition: { neq: [{ call: [tile.size.get, "width", 0] }, 32] }, then: [{ print: ["FAIL map"] }, { return: 1 }] }
      - if: { condition: { neq: [tset.usage.type, "usd"] },      then: [{ print: ["FAIL nullable $ref"] },  { return: 1 }] }
      - if: { condition: { neq: [tset.model, "a-1"] },           then: [{ print: ["FAIL scalar anyOf"] },   { return: 1 }] }
      # merge mode: every block variant in one flat model; the discriminator is a plain field
      - decl: [rsrc, string, "{\"content\":[{\"type\":\"tool\",\"name\":\"look\",\"input\":{\"a\":1}},{\"type\":\"text\",\"text\":\"Hi\"}],\"first\":null}"]
      - decl: [rep, Reply, { call: [sys.deserialize, rsrc, "Reply"] }]
      - if: { condition: { neq: [rep.content.len, 2] },          then: [{ print: ["FAIL merged list"] },    { return: 1 }] }
      - decl: [blk, Block, { at: [rep.content, 1] }]
      - if: { condition: { neq: [blk.type, "text"] },            then: [{ print: ["FAIL merged type"] },    { return: 1 }] }
      - if: { condition: { neq: [blk.text, "Hi"] },              then: [{ print: ["FAIL merged text"] },    { return: 1 }] }
      - decl: [tool, Block, { at: [rep.content, 0] }]
      - if: { condition: { neq: [tool.name, "look"] },           then: [{ print: ["FAIL merged name"] },    { return: 1 }] }
      # a fresh model with aliased fields: defaults fit each type, serialize writes the keys back
      - decl: [fresh, Tile]
      - set: [fresh.id_key, "n1"]
      - set: [fresh.extra_key, 5]
      - decl: [ftxt, string, { call: [sys.serialize, fresh] }]
      - decl: [fback, Tile, { call: [sys.deserialize, ftxt, "Tile"] }]
      - if: { condition: { neq: [fback.extra_key, 5] },          then: [{ print: ["FAIL alias round-trip"] }, { return: 1 }] }
      - if: { condition: { eq: [{ call: [ftxt.contains, "\"extra-key\":5"] }, 0] }, then: [{ print: ["FAIL alias key written"] }, { return: 1 }] }
      - print: ["foreign-api-ok"]
      - return: 0
EOT
cat > "$A/exodus.json" <<'EOT'
{
    "$schema": "exodus.project.config-1.0",
    "name": "foreign_api", "version": "0.1.0", "output_type": "executable",
    "sources": ["main.aiml"],
    "compiler": { "name": "$AIML", "lang_standard": "17", "flags": [] },
    "linker": { "name": "g++", "flags": ["-Wl,-rpath,$ORIGIN/../lib"],
                "libraries": ["aiml", "pthread", "dl"], "library_paths": ["$AIML_VENV/lib"] },
    "artifact_in_cwd": true, "optimization": "2", "debug": false, "jobs": 4,
    "env": { "AIML_MEM_V3": "1" },
    "schemed_model": [
      { "file": "schemas/api.json", "pointer": "#/components/schemas/TileSet" },
      { "file": "schemas/msg.json", "union": "merge" }
    ]
}
EOT
out=$(inv "$A"); rc=$?
check "OpenAPI pointer + merge build succeeds" '[ $rc -eq 0 ] && [ -x "$A/foreign_api" ]'
[ $rc -eq 0 ] || echo "$out" | tail -12
check "pointer: only the named type and what it references are generated" \
  '[ -f "$A/generated/api/TileSet.aiml" ] && [ -f "$A/generated/api/Tile.aiml" ] && [ -f "$A/generated/api/Usage.aiml" ] && [ ! -f "$A/generated/api/Unused.aiml" ]'
check "nullable anyOf [\$ref, null] → the \$ref type; [string, enum] → string" \
  'grep -q -- "- \[usage, Usage\]" "$A/generated/api/TileSet.aiml" && grep -q -- "- \[model, string\]" "$A/generated/api/TileSet.aiml"'
check "short / non-identifier keys get a field name + alias (spec/15)" \
  'grep -q -- "- \[id_key, string, \"\", { alias: \"id\" }\]" "$A/generated/api/Tile.aiml" && grep -q -- "- \[nw_key, string, \"\", { alias: \"NW\" }\]" "$A/generated/api/Corners.aiml" && grep -q -- "- \[extra_key, i64, 0, { alias: \"extra-key\" }\]" "$A/generated/api/Tile.aiml"'
check "a model field under a short key is a comment for now (no alias default works there)" \
  'grep -q "# to: a model field under a key that needs an alias" "$A/generated/api/Tile.aiml"'
check "type [string, null] → string; free-form values become a comment" \
  'grep -q -- "- \[note, string\]" "$A/generated/api/Tile.aiml" && grep -q "# params: free-form" "$A/generated/api/Tile.aiml" && grep -q "# anything: free-form" "$A/generated/api/Tile.aiml"'
check "merge: one flat model, discriminator as a field, clashing key left out" \
  'grep -q -- "- \[content, list<Block>\]" "$A/generated/msg/Reply.aiml" && grep -q -- "- \[type, string\]" "$A/generated/msg/Block.aiml" && grep -q -- "- \[name, string\]" "$A/generated/msg/Block.aiml" && grep -q "# data: differs" "$A/generated/msg/Block.aiml"'
check "merge: nullable oneOf field becomes a merged model, no union file" \
  'grep -q -- "- \[first, ReplyFirst\]" "$A/generated/msg/Reply.aiml" && ! grep -rq -- "- union:" "$A/generated/msg"'
check "the program reads foreign JSON through the generated models" \
  'o=$("$A/foreign_api" 2>&1); r=$?; [ $r -eq 0 ] && echo "$o" | grep -q "foreign-api-ok"'
[ $rc -eq 0 ] && { "$A/foreign_api" >/dev/null 2>&1 || echo "$("$A/foreign_api" 2>&1 | tail -3)"; }

echo "── a list of unions aborts in union mode (sys.deserialize cannot rebuild it yet) ──"
cat > "$A/exodus-listunion.json" <<'EOT'
{
    "$schema": "exodus.project.config-1.0",
    "name": "listunion", "version": "0.1.0", "output_type": "executable",
    "sources": ["main.aiml"],
    "compiler": { "name": "$AIML", "lang_standard": "17", "flags": [] },
    "linker": { "name": "g++", "libraries": ["aiml", "pthread", "dl"], "library_paths": ["$AIML_VENV/lib"] },
    "artifact_in_cwd": true, "env": { "AIML_MEM_V3": "1" },
    "schemed_model": [ "schemas/msg.json" ]
}
EOT
out=$(inv "$A" gen-hooks -c exodus-listunion.json); rc=$?
check "a list of oneOf items in union mode aborts and points at \"union\": \"merge\"" \
  '[ $rc -ne 0 ] && echo "$out" | grep -q "union\": \"merge"'

[ $fail -eq 0 ] && echo "schemagen: all checks passed" || echo "schemagen: FAILURES above"
exit $fail
