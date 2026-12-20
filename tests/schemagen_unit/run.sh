#!/usr/bin/env bash
# run.sh — direct, compile-free tests of the schema→model generator script (spec/77).
# Runs lib/hooks/schemagen.aiml directly (JIT) with AIML_BUILD_CONFIG in the environment — the
# same entry build.cpp uses for the implicit pre_compilation hook — and asserts the emitted .aiml
# text. This isolates the generator from compiling/linking a demo program, so a failure points
# straight at the generator. The end-to-end round-trip lives in tests/schemagen/run.sh.
set -uo pipefail
cd "$(dirname "$0")/../.."
ROOT="$PWD"
AIML="${AIML:-$ROOT/out/aiml/aiml}"
case "$AIML" in /*) ;; *) AIML="$ROOT/$AIML" ;; esac
SCHEMAGEN="$ROOT/lib/hooks/schemagen.aiml"
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
fail=0
ok()   { echo "  ok   $1"; }
bad()  { echo "  FAIL $1"; fail=1; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
export AIML_CACHE="$WORK/cache" AIML_MEM_V3=1

VENV="$WORK/v"
"$AIML" venv create "$VENV" > /dev/null 2>&1 || { echo "cannot make a venv"; exit 1; }
CLEANPATH="$VENV/bin:/usr/bin:/bin"

# Run the generator directly on a project dir; AIML_BUILD_CONFIG points it at the config.
gen() { (cd "$1" && env -i HOME="$WORK" AIML_CACHE="$AIML_CACHE" AIML_MEM_V3=1 PATH="$CLEANPATH" \
          AIML_VENV="$VENV" AIML_BUILD_CONFIG="$1/exodus.json" "$VENV/bin/aiml" "$SCHEMAGEN" 2>&1); }
# setup <dir> <schema-json>: minimal config naming the one schema the generator reads.
setup() { mkdir -p "$1"; printf '%s' "$2" > "$1/s.json"; printf '{ "name": "t", "schemed_model": ["s.json"] }' > "$1/exodus.json"; }
f() { echo "$1/generated/$2"; }   # path to a generated file

echo "── scalars and arrays ──"
D="$WORK/scalars"
setup "$D" '{"title":"Rec","type":"object","properties":{"name":{"type":"string"},"num":{"type":"integer"},"rate":{"type":"number"},"flag":{"type":"boolean"},"tags":{"type":"array","items":{"type":"string"}}}}'
out=$(gen "$D"); rc=$?
check "generator exits 0 and writes the model" '[ $rc -eq 0 ] && [ -f "$(f "$D" s/Rec.aiml)" ]'
[ $rc -eq 0 ] || echo "$out" | tail -6
check "string→string, integer→i64, number→f64, boolean→bool, array→list<string>" \
  'M="$(f "$D" s/Rec.aiml)"; grep -q -- "- \[name, string\]" "$M" && grep -q -- "- \[num, i64\]" "$M" && grep -q -- "- \[rate, f64\]" "$M" && grep -q -- "- \[flag, bool\]" "$M" && grep -q -- "- \[tags, list<string>\]" "$M"'
check "model header is well-formed (- model: / name: / fields:)" \
  'M="$(f "$D" s/Rec.aiml)"; grep -q "^- model:" "$M" && grep -q "^    name: Rec" "$M" && grep -q "^    fields:" "$M"'

echo "── nested inline object → its own type + file ──"
D="$WORK/nested"
setup "$D" '{"title":"Doc","type":"object","properties":{"author":{"type":"object","properties":{"full_name":{"type":"string"}}}}}'
gen "$D" >/dev/null 2>&1
check "field references the synthesized nested type" 'grep -q -- "- \[author, DocAuthor\]" "$(f "$D" s/Doc.aiml)"'
check "the nested type gets its own file" 'grep -q -- "- \[full_name, string\]" "$(f "$D" s/DocAuthor.aiml)"'
check "the parent imports the nested sibling" 'grep -q "import: \"DocAuthor.aiml\"" "$(f "$D" s/Doc.aiml)"'

echo "── \$ref / \$defs → its own type + file ──"
D="$WORK/ref"
setup "$D" '{"title":"Ord","type":"object","$defs":{"Addr":{"type":"object","properties":{"city":{"type":"string"}}}},"properties":{"ship":{"$ref":"#/$defs/Addr"}}}'
gen "$D" >/dev/null 2>&1
check "the \$ref field is typed as the referenced type" 'grep -q -- "- \[ship, Addr\]" "$(f "$D" s/Ord.aiml)"'
check "the referenced definition is emitted as its own file" 'grep -q "name: Addr" "$(f "$D" s/Addr.aiml)" && grep -q -- "- \[city, string\]" "$(f "$D" s/Addr.aiml)"'

echo "── array of \$ref → list<T> + element file ──"
D="$WORK/arrref"
setup "$D" '{"title":"Bag","type":"object","$defs":{"Item":{"type":"object","properties":{"sku":{"type":"string"}}}},"properties":{"items":{"type":"array","items":{"$ref":"#/$defs/Item"}}}}'
gen "$D" >/dev/null 2>&1
check "array of \$ref → list<ElementType>" 'grep -q -- "- \[items, list<Item>\]" "$(f "$D" s/Bag.aiml)"'
check "the element type is emitted" 'grep -q "name: Item" "$(f "$D" s/Item.aiml)"'

echo "── allOf → merged into one model ──"
D="$WORK/allof"
setup "$D" '{"title":"Usr","type":"object","$defs":{"Stamps":{"type":"object","properties":{"created":{"type":"integer"}}}},"allOf":[{"$ref":"#/$defs/Stamps"}],"properties":{"nick":{"type":"string"}}}'
gen "$D" >/dev/null 2>&1
check "own property and allOf part merge into the one model" \
  'M="$(f "$D" s/Usr.aiml)"; grep -q -- "- \[nick, string\]" "$M" && grep -q -- "- \[created, i64\]" "$M"'
check "the allOf part is NOT emitted as a separate type" '[ ! -f "$(f "$D" s/Stamps.aiml)" ]'

echo "── additionalProperties → map<string:T> ──"
D="$WORK/addprops"
setup "$D" '{"title":"Box","type":"object","additionalProperties":{"type":"number"},"properties":{"lbl":{"type":"string"}}}'
gen "$D" >/dev/null 2>&1
check "additionalProperties:number → a map<string:f64> field named additional" \
  'grep -q -- "- \[additional, map<string:f64>\]" "$(f "$D" s/Box.aiml)"'

echo "── enum → base scalar type ──"
D="$WORK/enum"
setup "$D" '{"title":"Cfg","type":"object","properties":{"mode":{"type":"string","enum":["on","off"]},"lvl":{"enum":[1,2,3]}}}'
gen "$D" >/dev/null 2>&1
check "string enum → string; type-less integer enum → i64" \
  'M="$(f "$D" s/Cfg.aiml)"; grep -q -- "- \[mode, string\]" "$M" && grep -q -- "- \[lvl, i64\]" "$M"'

echo "── barrel + dedup ──"
D="$WORK/barrel"
setup "$D" '{"title":"Pair","type":"object","$defs":{"Geo":{"type":"object","properties":{"lat":{"type":"number"}}}},"properties":{"src":{"$ref":"#/$defs/Geo"},"dst":{"$ref":"#/$defs/Geo"}}}'
gen "$D" >/dev/null 2>&1
check "barrel imports every emitted type" \
  'B="$(f "$D" s.aiml)"; grep -q "s/Pair.aiml" "$B" && grep -q "s/Geo.aiml" "$B"'
check "a type referenced twice is emitted once (dedup)" \
  'n=$(grep -c "s/Geo.aiml" "$(f "$D" s.aiml)"); [ "$n" -eq 1 ]'

echo "── oneOf / anyOf → type union (spec/78) ──"
D="$WORK/union_ok"
setup "$D" '{"title":"Shape","type":"object","$defs":{"Cir":{"type":"object","properties":{"rad":{"type":"integer"}}},"Box":{"type":"object","properties":{"side":{"type":"integer"}}}},"properties":{"form":{"oneOf":[{"$ref":"#/$defs/Cir"},{"$ref":"#/$defs/Box"}]}}}'
out=$(gen "$D"); rc=$?
check "oneOf of objects → exit 0 and a union type file" '[ $rc -eq 0 ] && [ -f "$(f "$D" s/ShapeForm.aiml)" ]'
[ $rc -eq 0 ] || echo "$out" | tail -6
check "the union declares a discriminator enum + one member per variant (F78-1)" \
  'U="$(f "$D" s/ShapeForm.aiml)"; grep -q -- "- enum: { name: ShapeFormKind, values: \[ Cir, Box \] }" "$U" && grep -q -- "- union: { name: ShapeForm, type_enum: ShapeFormKind, types: \[ Cir, Box \] }" "$U"'
check "each variant is its own type/file and the field is ptr<Union>" \
  '[ -f "$(f "$D" s/Cir.aiml)" ] && [ -f "$(f "$D" s/Box.aiml)" ] && grep -q -- "- \[form, ptr<ShapeForm>\]" "$(f "$D" s/Shape.aiml)"'

echo "── errors abort with a clear, non-zero message ──"
D="$WORK/err_oneof"
setup "$D" '{"title":"Bad","type":"object","properties":{"kind":{"oneOf":[{"type":"string"},{"type":"integer"}]}}}'
out=$(gen "$D"); rc=$?
check "a scalar oneOf → non-zero exit naming the F78-8 rule" '[ $rc -ne 0 ] && echo "$out" | grep -qi "union members"'

echo "── foreign keys and shape-less values (F77-10, §4) ──"
D="$WORK/short_key"
setup "$D" '{"title":"Shrt","type":"object","properties":{"id":{"type":"string"},"NW":{"type":"integer"},"extra-key":{"type":"boolean"}}}'
out=$(gen "$D"); rc=$?
check "a <3-char / non-identifier key → a field name + alias (spec/15)" \
  '[ $rc -eq 0 ] && S="$(f "$D" s/Shrt.aiml)" && grep -q -- "- \[id_key, string, \"\", { alias: \"id\" }\]" "$S" && grep -q -- "- \[nw_key, i64, 0, { alias: \"NW\" }\]" "$S" && grep -q -- "- \[extra_key, bool, false, { alias: \"extra-key\" }\]" "$S"'
[ $rc -eq 0 ] || echo "$out" | tail -6

D="$WORK/notype"
setup "$D" '{"title":"Huh","type":"object","properties":{"what":{"description":"no type here"},"name":{"type":"string"}}}'
out=$(gen "$D"); rc=$?
check "a property with no type/\$ref/enum/allOf → a comment, not a field (any JSON value)" \
  '[ $rc -eq 0 ] && S="$(f "$D" s/Huh.aiml)" && grep -q "# what: free-form" "$S" && grep -q -- "- \[name, string\]" "$S"'

D="$WORK/nullable"
setup "$D" '{"title":"Opt","type":"object","$defs":{"Geo":{"type":"object","properties":{"lat":{"type":"number"}}}},"properties":{"geo":{"anyOf":[{"$ref":"#/$defs/Geo"},{"type":"null"}]},"note":{"type":["string","null"]},"cnt":{"anyOf":[{"type":"integer"},{"type":"null"}]}}}'
out=$(gen "$D"); rc=$?
check "nullable anyOf / type [T, null] → T (the null alternative only makes it optional)" \
  '[ $rc -eq 0 ] && S="$(f "$D" s/Opt.aiml)" && grep -q -- "- \[geo, Geo\]" "$S" && grep -q -- "- \[note, string\]" "$S" && grep -q -- "- \[cnt, i64\]" "$S"'

[ $fail -eq 0 ] && echo "schemagen_unit: all checks passed" || echo "schemagen_unit: FAILURES above"
exit $fail
