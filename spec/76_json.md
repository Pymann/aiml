# 76 - JSON Documents

## 1. Goal

AIML provides a read-only `json` namespace for parsing and traversing JSON
documents.  It is intended for programs that consume structured configuration,
API responses, manifests, or schema declarations without treating JSON as
unstructured text.  It is the read primitive the build-hook schema→model
generator (spec/68) and agentic workflows build on.

The namespace is modelled on the `yaml` namespace (spec/60): the same ownership
rules, the same navigation shape, the same "parse failure is data" contract.  It
is backed by the vendored yyjson reader.  It does not evaluate JSON as AIML code,
mutate parsed documents, preserve formatting, or infer an application schema.
Writing JSON is a separate, later slice.

## 2. Types

`json_doc` and `json_node` are opaque language types.  A document is owned through
`ptr<json_doc>`; a node is a non-owning view into its document and is bound as
`ref<json_node>` (spec/61 §2.1 borrowed view, §5.4):

```yaml
- decl: [doc, ptr<json_doc>]
- decl: [node, ref<json_node>]
```

`json.root`, `json.get`, `json.item` and `json.value` return borrowed node views, so
they are bound as `ref<json_node>`.  A view is never a second owner (spec/61 §5.4):
binding a `json.get` read to `ptr<json_node>` is a compile error, since only the
`ptr<json_doc>` from `json.parse` owns, and only it is released.

Nodes have one of these kinds:

| Constant | Meaning |
|---|---|
| `json.null` | null or absent node |
| `json.bool` | `true` / `false` |
| `json.int` | number with no fractional part (yyjson integer subtype) |
| `json.float` | number with a fractional part / exponent (yyjson real subtype) |
| `json.string` | string value |
| `json.array` | ordered list of nodes |
| `json.object` | mapping of string keys to nodes |

`json.kind` returns these `i32` constants.  `int` and `float` are split so a consumer
can choose `json.as_int` versus `json.as_float` without reparsing scalar text.  A null
pointer is treated as an absent node and has kind `json.null`.

## 3. Parsing

```yaml
- decl: [source, string, "{\"name\": \"Ada\"}"]
- decl: [file_path, path, "config.json"]
- decl: [parsed_doc, ptr<json_doc>, { call: [json.parse, source] }]
- decl: [file_doc, ptr<json_doc>, { call: [json.parse_file, file_path] }]
- decl: [parse_error, string, { call: [json.error, parsed_doc] }]
- call: [json.free, parsed_doc]
- call: [json.free, file_doc]
```

`json.parse` parses the supplied UTF-8 string.  `json.parse_file` reads and parses a
UTF-8 file.  Both return a document handle even when parsing fails.  `json.error`
returns an empty string on success; otherwise it returns a human-readable parser or
read error.  A failed document has no root node.

Parsing failure is data, not an implicit program termination.  AIML code decides
whether to report the error, continue, or call `sys.exit`.

`json.free` releases the document and invalidates its root and every node derived from
it.  It is safe to call once with a null pointer; using an invalidated non-null node is
a runtime error that is diagnosed, not a dereference of freed memory.

A `json_doc` is a unique owned resource (spec/61 §2.1 Class 4): the `ptr<json_doc>`
returned by `json.parse` / `json.parse_file` is released automatically when its owning
local goes out of scope (every exit, spec/61 §9.1).  Returning, pushing or storing the
document moves it — the scope release is erased so the new owner releases it once.
`json.free` on a local is an early release that nulls the local, so the scope release is
then a no-op.  A `json_node` is a non-owning view and is never released on its own.

## 4. Root And Node Inspection

```yaml
- decl: [root, ref<json_node>, { call: [json.root, doc] }]
- decl: [kind, i32, { call: [json.kind, root] }]
- decl: [count, i32, { call: [json.len, root] }]
- decl: [text, string, { call: [json.scalar, root] }]
- decl: [normalized, string, { call: [json.dump, root] }]
```

`json.root` returns the document root, or null when the document did not parse.

`json.len` returns the number of elements for an array or object; for scalar, null and
invalid nodes it returns `0`.

`json.scalar` returns a string rendering of a scalar node: the string value itself for a
string, `"true"`/`"false"` for a bool, the decimal text for a number, and `""` for
arrays, objects, null and invalid nodes.

`json.dump` returns the node re-serialized as compact JSON (`""` for an invalid node).

## 5. Typed Scalar Reads

```yaml
- decl: [n, i64, { call: [json.as_int, node] }]
- decl: [x, f64, { call: [json.as_float, node] }]
- decl: [b, i32, { call: [json.as_bool, node] }]
```

`json.as_int` returns the `i64` value of a number (truncating a real), `1`/`0` for a
bool, and `0` otherwise.  `json.as_float` returns the `f64` value of a number and `0.0`
otherwise.  `json.as_bool` returns `1` for `true`, else `0`.  These read the parsed
value directly; they do not reparse scalar text.

## 6. Object And Array Navigation

```yaml
- decl: [name, ref<json_node>, { call: [json.get, root, "name"] }]
- decl: [first_key, string, { call: [json.key, root, 0] }]
- decl: [first_val, ref<json_node>, { call: [json.value, root, 0] }]
- decl: [elem, ref<json_node>, { call: [json.item, array_node, 2] }]
```

`json.get` looks a key up in an object and returns its value view, or null when the key
is absent or the node is not an object.  `json.key` and `json.value` return the key
string and value view at an ordered index of an object (insertion order; `""` / null when
out of range).  `json.item` returns the array element at an index, or null when out of
range or the node is not an array.  Every returned node is a borrowed view that stays
valid until the owning document is freed.
