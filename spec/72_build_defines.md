# Build constants — `defines`, compile-time `if:` and `when:` (decided 2026-11-29)

One source, several builds.  The case that asked for it: a program built **with** a licence check
(a package from kontor) and **without** one, from the same files, where the build without the check
contains no licence code at all and the build with it has no switch that a user could flip at run
time.  The two builds differ in one value; the build configurations say which (spec/68 §7.6,
`extends`), and the program reads it as an ordinary constant.

There is no textual preprocessor.  A define is a **value**, and what the compiler decides with it is
decided on the program, not on its text.

## 1. Defines

- **F72-1** **Where a define comes from.**  The `defines` object of a build configuration
  (spec/68 §7, F68-81) — `aiml build` hands it to every `.aiml` compile of that configuration — or
  `--define <name>=<value>` on the compiler's command line, which may be given more than once (the
  last one for a name wins).  C and C++ sources of the same configuration keep getting `-D` as
  before.
- **F72-2** **Same syntax as a JSON field.**  The name is an aiml identifier (spec/49 §23: three
  characters at least); the value is JSON: `true`/`false`, a number, a string, an array or an object.
  `null` is an error.  On the command line the value is written the same way
  (`--define license_check=true`, `--define edition='"pro"'`).
- **F72-3** **A define is a constant global.**  Every file of the compilation that names it
  (the root file, its imports, a header read of an import) gets it as if
  `- decl: [<name>, <type>, <value>, { const: true }]` were written at its top level.  A file that
  does not name it does not get it.
- **F72-4** **It overrides a global of the same name.**  If the file declares a top-level `decl:`
  of that name, that declaration's value is replaced by the define's, its declared type stays, and
  it becomes `const`.  The declared initializer is not evaluated.  A value that does not fit the
  declared type (a string for a `bool`, `300` for an `i8`, a fraction for an integer) is an error
  that names the define and the declaration.  Without a define the declaration is what it says.
- **F72-5** **The type of a define without a declaration** comes from its JSON value: `bool`; a
  whole number `i64`; a number with a fraction or exponent `f64`; `string`; an array of scalars of
  one kind `list<T>`; an object whose values are scalars of one kind `map<string:T>`.  Anything else
  (an empty array, mixed kinds, nesting) needs a declaration that says the type.
- **F72-6** **A global the code reads must exist.**  A name that is neither declared nor defined is
  the usual undefined-symbol error; its message says so: `Undefined variable: license_check (no
  global, no define)`.  A program that relies on a define is therefore built with it in every
  configuration — the base configuration sets the default (spec/68 §7.6).
- **F72-7** **A define is constant.**  `set:` on it is the error of a `const` global (spec/03).
  That holds also for a global it overrides that was not `const`: a switch the program could flip
  at run time would defeat the reason defines exist.
- **F72-8** **A define no file names** is reported: `define 'licence_check' is read by no file of
  this compilation` — a misspelt name in a configuration must not build the other variant quietly.
  It is a warning, not an error, because a configuration may set defines for several programs.
- **F72-9** **Caching and bundles.**  The defines are part of the key of the object cache
  (spec/29_2 §12): two variants never share an object.  A bundle that uses a define carries its
  constant declaration like any other global (spec/29_2 §22), so the receiver compiles the same
  value, and the bundle's code id differs between variants.

## 2. Decided at compile time

- **F72-10** **An `if:` whose condition is known is decided by the compiler.**  A condition made
  only of literals and of `const` globals of the same file that have a literal value — defines are
  such globals — combined with `not`, `and`, `or`, `eq` and `neq`, is evaluated while compiling.
  Only the branch taken is compiled; the other one is not compiled, so it may call functions that
  do not exist in this variant.  It is still parsed.  Any other condition is an ordinary `if:`.
- **F72-11** **`when:` chooses top-level declarations.**

  ```yaml
  - when:
      condition: license_check
      then:
        - import: "@kontor_license/license.aiml"
        - def: { name: gate_check, return: i32, body: [{ return: { call: [license_verify] } }] }
      else:
        - def: { name: gate_check, return: i32, body: [{ return: 0 }] }
  ```

  The items of the branch taken are top-level items of the file, exactly as if they were written
  there — imports, functions, models, globals, further `when:`.  The branch not taken is **not
  read**: an import in it is not resolved, so the build without the licence check needs no licence
  package.  `else:` may be left out.
- **F72-12** **What a `when:` condition may use**: literals, defines, and top-level `const` globals
  of the same file with a literal value, with the operators of F72-10.  A condition that cannot be
  decided that way — a function call, a non-`const` global — is an error, because there is no run
  time at which a top-level declaration could be chosen.
- **F72-13** **Layout.**  `then:` and `else:` are block lists, one item per `- `; a flow list
  (`then: [...]`) is an error that says so; only the empty list `[]` may be written as one.  The lines of the items keep their numbers, so a
  diagnostic in a chosen declaration points at the line in the file.

## 3. The licence check, worked through

The program, once:

```yaml
- when:
    condition: license_check
    then:
      - import: "@kontor_license/license.aiml"

- def:
    name: main
    return: i32
    body:
      - if:
          condition: license_check
          then:
            - if:
                condition: { neq: [{ call: [kontor_license.verify, "app"] }, 0] }
                then: [{ print: ["no valid licence"] }, { return: 3 }]
      - print: ["running"]
      - return: 0
```

The configurations (spec/68 §7.6):

```json
// exodus.base.json — everything, not built itself
{ "$schema": "exodus.project.config-1.0", "abstract": true,
  "output_type": "executable", "sources": ["src/main.aiml"],
  "defines": { "license_check": false } }

// exodus.json — the build without the check
{ "$schema": "exodus.project.config-1.0", "extends": "exodus.base.json", "name": "app" }

// exodus-licensed.json — the build with it
{ "$schema": "exodus.project.config-1.0", "extends": "exodus.base.json", "name": "app-licensed",
  "defines": { "license_check": true } }
```

`app` contains neither the import nor the call; `app-licensed` contains both and no way to skip
them.  What a compile-time check cannot do is protect a binary against patching — the licence
package verifies a signed licence for that.

Tests: `tests/defines/run.sh` (both variants of this example, override and type errors, the
warning of F72-8, the cache key), `tests/test_defines_if_fold.aiml`, `tests/test_defines_when.aiml`.
