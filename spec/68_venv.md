# 68 — aiml environments (venv)

An **aiml environment** ("venv") is one directory that carries a compiler, its runtime library
and installed packages, so that nothing else has to know where aiml was built.  Projects name
`aiml` and `libaiml`, never a path into somebody's build tree.  The same directory is what a
cosmos pipeline stage leaves behind as a layer (cosmos doc/spec/110 F110-112) and what ufo checks
out again (`ufo layer apply`), so a venv is built once and then only moved around.

## 1. Layout

```
<venv>/
  bin/aiml                       the compiler (JIT runner and object compiler)
  bin/<tool>                     installed tools: cosmos · kontor · ufo (§6)
  lib/libaiml.so                 the runtime library AOT programs link against
  lib/aiml/aiml.packages.json    the venv's package table (spec/21 §3.1)
  lib/aiml-builtin/<name>/…      the aiml libraries that come with the compiler (F68-139)
  lib/aiml/aiml.installed.json   what `install` placed, and where it came from (§6; only
                                 once something is installed)
  lib/aiml/<package>/…           installed packages, one directory each
  lib/aiml/aiml.assets.json      the asset packages `asset install` placed (§9)
  lib/aiml/aiml.release.json     the release `update` placed (§10; only once updated)
  assets/<project>/…             asset packages, one directory per project (§9)
  lib/aiml/aiml.services/        the services of the installed tools, a file each (§16)
  env                            the environment, for `. <venv>/env`
  kontor.env                     the kontor this venv belongs to, and its token (§3.1; by hand)
  .lock/                         who uses the venv and who changes it (§17; made on first use)
  __aiml_cache/                  the venv's object cache (F68-2; made on first use)
  __exodus_cache/                the venv's build cache: apt and git packages (F68-2)
```

- **F68-1** `bin/aiml` has `RUNPATH $ORIGIN/../lib`, `lib/libaiml.so` has `RUNPATH $ORIGIN`.
  A library placed into `lib/` (the load chain of cosmos doc/spec/94 §5) is found from both
  without `LD_LIBRARY_PATH` and without `ldconfig`.  The system directories the build adds stay
  behind `$ORIGIN`, so a library in the venv wins over a system copy.
- **F68-2** **A venv keeps both caches, and only there** (decided 2026-12-19).  An aiml that
  lies in a venv (`<venv>/bin/aiml`, or a program loading `<venv>/lib/libaiml.so`) uses
  `<venv>/__aiml_cache` as its object cache (spec/29_2 §12) and `<venv>/__exodus_cache` as its
  build cache (§7.2, §7.3), whatever directory it runs in; `AIML_CACHE` and `EXODUS_CACHE` do
  not move them, and no project or working directory gets a cache of its own.  `aiml venv <verb>`
  (F68-3) works in the caches of the venv it works on, whichever aiml runs it.  An aiml outside
  a venv (a build tree) keeps the old rule: `$AIML_CACHE`, else `./__aiml_cache`; `$EXODUS_CACHE`,
  else the active venv's `$AIML_VENV/__exodus_cache`, else `./__exodus_cache`.  The caches are
  this machine's: they are **not** part of a layer — §11 leaves both out of the image — so two
  builds of the same sources still give the same layer.
- **F68-3** **Only `create` names a directory** (decided 2026-12-19).  `aiml venv create <dir>`
  (§2) makes or refreshes a venv; every other subcommand — `install`, `publish`, `list`,
  `remove`, `asset`, `deps`, `cdb`, `update`, `activate`, `service` — works on the **active venv**: `$AIML_VENV` (set by
  `. <venv>/env`, F68-20), else the venv the running aiml lies in.  An `AIML_VENV` that is no
  venv, or no active venv at all → exit 1, and the message names `. <venv>/env` and
  `aiml venv create <dir>`.  An unknown first word is refused, not taken as a directory:
  `aiml venv asset` with no venv used to create a venv called `asset`.

## 2. Creating and updating: `aiml venv create <dir> [--runtime <libaiml.so>]`

`--runtime` belongs to `create` only; another subcommand with it is refused.

- **F68-10** Creates `<dir>` (and its parents) with the layout of §1: copies the running
  compiler to `bin/aiml` and the runtime to `lib/libaiml.so`, creates `lib/aiml/` with an empty
  table `{"packages": {}}` if none exists, and writes `env`.  `<dir>` is made absolute first.
- **F68-11** The runtime is `--runtime <path>`, else the first that exists of
  `<exe>/../lib/libaiml.so` (running from a venv) and `<exe>/../libaiml/libaiml.so` (running from
  the build tree, `out/aiml/aiml` next to `out/libaiml/libaiml.so`).  `<exe>` is the directory
  of the running binary.  None found → exit 1, and the message names `--runtime`.
- **F68-12** Every file is written to `<name>.tmp.<pid>` and renamed into place, so a compiler
  that is running from the venv while it is updated keeps its old image.  A source that **is**
  the target (`<venv>/bin/aiml venv create <venv>`) is left alone.
- **F68-13** `<dir>` must be missing, empty or a venv already (it has an `env` whose first line
  is the venv marker of §3).  Anything else → exit 1, nothing written — `aiml venv create /usr` must not
  scatter files into a system directory.
- **F68-14** Running it again is the update: new compiler and runtime, the same packages, the
  table kept.  Running it from a moved venv for its new place (`<new>/bin/aiml venv create <new>`) only
  rewrites `env`; the binaries are relocatable by F68-1.

## 3. `env`

```sh
# aiml venv — written by `aiml venv`; use with `. <venv>/env`
export AIML_VENV='/opt/aiml'
export AIML='/opt/aiml/bin/aiml'
export PATH='/opt/aiml/bin'"${PATH:+:$PATH}"
```

- **F68-20** The first line is the marker F68-13 checks.  The file is POSIX `sh`, and it sets
  only these three variables.  A path is single-quoted; a path with a single quote is refused
  (exit 1), so the file cannot be made to run anything.
- **F68-21** `AIML` names the compiler.  A tool that runs the compiler (`aiml build`, test drivers)
  takes `$AIML`, then `$AIML_VENV/bin/aiml` when a venv is named, then `aiml` from `PATH` —
  never a path of its own.  The venv comes before `PATH`: a build that links against one venv
  must not be compiled by another venv's compiler that happens to be first on the path.
- **F68-22** A program built against the venv links `-L$AIML_VENV/lib -laiml`.  If it is
  installed into `<venv>/bin`, it gets `RUNPATH $ORIGIN/../lib`; elsewhere it gets
  `RUNPATH $AIML_VENV/lib`.  `env` sets neither `LIBRARY_PATH` nor `LD_LIBRARY_PATH`: what a
  binary needs is in the binary, so it runs without the venv's environment too.
- **F68-23** **How a project says that** — in a build configuration (`exodus.json`, §7), two
  placeholders are expanded:

  ```json
  "compiler": { "name": "$AIML" },
  "linker":   { "library_paths": ["$AIML_VENV/lib"],
                "flags": ["-Wl,-rpath,$ORIGIN/../lib"] }
  ```

  `$AIML` becomes the compiler of F68-21 (`$AIML` from the environment, else `aiml` from `PATH`),
  `$AIML_VENV` the venv root (`$AIML_VENV`, else the venv the resolved compiler belongs to,
  F68-31).  `$AIML_VENV` is substituted before `$AIML`, since one is a prefix of the other.
  **Nothing else is expanded**: `$ORIGIN` in a RUNPATH must reach the linker as those seven
  characters, so a general variable expansion would be wrong here.  A placeholder that cannot be
  resolved is an error naming `. <venv>/env` — not an empty string, which would silently build
  against whatever the host happens to have.  A project that writes a path into somebody's build
  tree instead (`../aiml/out/aiml/aiml`) keeps working; it just only builds where that tree is.

### 3.1 `kontor.env` (decided 2026-12-19)

```sh
KONTOR_URL=https://kontor.example:8443
KONTOR_TOKEN=…
KONTOR_CA=kontor-ca.pem
```

- **F68-180** A venv may hold one `kontor.env` at its root, written by hand: the kontor it gets its
  things from.  `NAME=value` lines; `export`, quotes and `#` lines are allowed, so a shell can
  source the file too.  `KONTOR_URL` is required, `KONTOR_TOKEN` and `KONTOR_CA` (a certificate
  file; relative: in the venv) are not.  aiml **reads** the file and runs nothing in it.
- **F68-181** **Where there is one, only it counts.**  Every command of the venv that talks to
  kontor takes address and token from it; `--kontor <url>` becomes unnecessary, and another address
  on the command line is ignored with a line saying so, like `$KONTOR_TOKEN` of the environment.
  Without the file everything is as before: `--kontor`, `$KONTOR_TOKEN`, `$AIML_WSS_CA`.  A
  `kontor.env` that cannot be read or has no `KONTOR_URL` ends the command — going on with
  another kontor would be the one thing the file is there to prevent.  `update` without
  `--github` takes the newest release of the venv's major from this kontor (its registry lists the
  versions, `GET /v2/aiml/tags/list`).
- **F68-182** **The token stays where it is.**  A `kontor.env` others can read gets a warning
  (`chmod 600`).  Its token goes to that kontor alone (F68-63), is printed nowhere and is not
  passed on to a program aiml starts.  The file never leaves the venv: `publish --oci` (§11) leaves
  it out — with every file at the venv's root whose name contains `kontor.env`, such as an
  editor's `kontor.env~` — a package (§15) that holds one is not sent, `update` and `create` do
  not touch it.

### 3.2 aiml and its own environment (decided 2026-12-19)

- **F68-185** **`<venv>/bin/aiml` needs no loaded `env`.**  An aiml that lies in a venv sets
  `AIML_VENV`, `AIML` and `PATH` for itself and everything it starts, as `. <venv>/env` would,
  before it does anything else: `/opt/venv/bin/aiml build` in a script, a service or a CI step
  links against `/opt/venv`, and its hooks and entrypoints (spec/75) find that aiml.  Its own venv
  wins over another active one, all three variables together: half of each would link one venv's
  library with the other's compiler.  What a command works **on** is unchanged: `aiml venv <verb>`
  takes the venv `$AIML_VENV` named when it was called (F68-3).  An aiml outside a venv changes
  nothing.
- **F68-186** **`aiml venv activate`** starts `$SHELL` (else `/bin/sh`) with these three variables
  and everything else as it was — directory, variables, terminal.  `exit` leaves it.  It is the
  one line for a person who does not want to think about `.`; `. <venv>/env` stays and is what a
  script or a CI job uses, since a new shell would not end there.  In a shell that `activate`
  started for the same venv it says so and starts no second one.

Tests: `tests/venv/run.sh` (§3.2), `tests/package/run.sh` (§3.1).

## 4. Packages of a venv

- **F68-30** The venv's table is the **last** in the lookup order of spec/21 §3.1: after a
  host-set table, `$AIML_PACKAGES`, and `aiml.packages.json` in the working directory or upward
  from the importing file comes `<venv>/lib/aiml/aiml.packages.json` of the venv the compiler
  belongs to.  A project's own table always wins.
- **F68-31** "The venv the compiler belongs to": the file that contains the compiler (the
  `aiml` binary, or `libaiml.so` in a host such as the cosmos agent) is `<root>/bin/aiml` or
  `<root>/lib/libaiml.so`, and `<root>/env` carries the marker.  It is found from the image
  itself (`dladdr`), not from `AIML_VENV`, so a compiler always reads its own venv's packages
  and not those of the environment it was started from.
- **F68-32** A relative `path` in the venv's table is relative to `lib/aiml/` (spec/21: to the
  table's directory), so a moved venv keeps its packages.

## 5. As a layer

- **F68-40** A cosmos stage that creates the venv in the root (`aiml venv create /opt/aiml`) is the
  stage whose upper directory becomes the venv layer; `push:` cuts after it.  Nothing outside
  `/opt/aiml` is needed: no symlink to a host path, no `/etc/ld.so.conf.d` entry.
- **F68-41** `ufo layer apply <dir> <layer>` gives the venv back under `<dir>/opt/aiml`;
  `. <dir>/opt/aiml/env` is enough to use it there.  Moved there, F68-14 rewrites `env`.

Tests: `tests/venv/run.sh` (layout, RUNPATHs, `env` and `AIML`/`PATH`, a JIT run from `PATH`,
an AOT program in `bin/` against the venv's runtime, the venv's package table and its precedence,
refusing a foreign directory, update from inside the venv, a moved venv; F68-3: no active venv,
the old `aiml venv <dir>` form and a bad `AIML_VENV` refused, `AIML_VENV` and the venv's own aiml
naming the venv; F68-2: the venv's aiml caches in the venv only, installs, kontor fetches and
updates in `<venv>/__aiml_cache`).  `tests/build/run.sh` checks exodus' cache in
`<venv>/__exodus_cache` and none in the project; `tests/venv_deps/run.sh` the same for
`deps fetch` without `--cache`.

## 6. Installing tools — `aiml venv install <name> <source>`

§1–§5 give a venv the compiler, the runtime and importable packages.  §6 adds the **tools** that
are written in aiml and built with it — cosmos, kontor, ufo — so that a machine with a venv has
them without anybody cloning a repository by hand.

```
aiml venv install <name> --git <url> [--ref <tag|branch|commit>]
aiml venv install <name> --path <dir>
aiml venv install <name> --kontor <url> [--version <v>]      (§6.1)
aiml venv install --all --kontor <url>                       (§6.1, F68-66)
aiml venv install --all --path <dir>                         (F68-68)
aiml venv publish [<name>] [--path <dir>] --kontor <url> [--overwrite]   (§6.3)
aiml venv list
aiml venv remove <name>
```

- **F68-50** **Sources.**  `--git` is the normal one: the ref is resolved to a commit with
  `git ls-remote <url> <ref>` **before** the clone, so what was built is written down (`HEAD` is
  the default).  `--path <dir>` installs a local tree — for a tool that has no repository yet, and
  for testing; its origin is recorded as `path:<absolute>` and `list` marks it **unreproducible**,
  because nobody can say later what was in that directory.
- **F68-51** The fetcher is `git` from `PATH`.  Missing → exit 1, and the message names it.  ufo
  is the git client of this ecosystem, but a venv must be able to install **ufo itself**, so the
  first fetch cannot depend on it; `--vcs ufo` (later) chooses the venv's own `bin/ufo` instead.
- **F68-52** **Fetched and built in the venv's cache only** (F68-2): the clone and the build live
  under `<venv>/__aiml_cache/venv_tools/<name>/<commit>/`.  A directory that already holds that
  commit is reused, so a second install does not clone again.  The venv's layout (`bin/`, `lib/`,
  `assets/`) receives **results only** — it stays what §5 can cut as a layer, the caches left out.
- **F68-53** **The build is the tool's own.**  In the fetched tree, `install` runs the venv's own
  `aiml build --all` (§7) — no exodus, no Python (decided 2026-11-25) — with `AIML_VENV`, `AIML`
  and `PATH` pointing at the **target venv**: a tool is built by the compiler it will live next
  to, and links against that venv's runtime (F68-22).  The build runs as a child process of the
  target venv's `bin/aiml`, so an install from one venv into another uses the target's compiler.
  A failed build installs nothing (exit 1, the build's output is passed through).
  **`configs` names them instead** when `--all` is not what makes the tool: then each named
  configuration is built on its own (`aiml build -c <file>`), in the order given, and the first
  failure ends the install.  cosmos is the reason the field exists — its `--all` is 62
  configurations, among them every test binary and five wasm builds that need an emsdk clone, so a
  tool that waited for `--all` to be green would never install.  A repository with one
  configuration says nothing and gets `--all`.
  A tool whose build configuration names a **build tree** instead (ufo's `exodus.json` has
  `"name": "../aiml/out/aiml/aiml"` and `-L../aiml/out/libaiml`) is refused with exactly that
  reason: it would be built by a foreign compiler and link against a library that is not in the
  venv.  Taking the compiler from `$AIML` and the runtime from `$AIML_VENV/lib` (F68-21, F68-22)
  is therefore the entry ticket for a tool, not a detail of its project.
- **F68-54** **The repository says what to install**, in `aiml.tool.json` at its root:

  ```json
  { "name": "cosmos", "version": "0.1.0",
    "configs":   ["exodus-cosmosd.json", "exodus-api.json"],
    "programs":  ["cosmosd", "cosmos-api"],
    "libraries": ["libcosmos_console_offer.so"],
    "package":   "." }
  ```

  `configs` is F68-53, `programs` go to `<venv>/bin/`, `libraries` to `<venv>/lib/`, `files` anywhere
  else in the venv (F68-54a), and `package` names the directory
  of the source tree that becomes the importable package `lib/aiml/<name>/` (spec/21 §3.1), copied
  in and entered in the table with a path relative to `lib/aiml/` (F68-32).  Every key is optional
  except `name`; a tool may be only programs (cosmos) or only a package.  `package` is usually
  `"."` — the repository root, so that `@ufo/lib/registry.aiml` (spec/21 §3.1) means what it says.
  Copying it in **skips what the build left there** — `.git`, `out`, `build`, `__aiml_cache`,
  `__exodus_cache` and `*.o`: those are not part of the package, and a venv is a layer that must
  not grow by a build tree or differ per machine.  The `programs` and `libraries` of this install
  are skipped too — they are in `bin/` and `lib/` already, and a second copy inside the package
  would be the same bytes under a name nobody loads.  **No file → exit 1**
  („the repository has no aiml.tool.json"), and nothing is guessed: a venv that installed by
  guessing would not be the same venv as the next one.  The `name` must match the install's
  `<name>`.
- **F68-54a** **Other build outputs — `files`** (decided 2026-12-15).  What is neither a program
  nor a library nor the package — a browser client (`client.html`, `.js`, `.wasm`, `.data`),
  templates, static data — is listed under `files`:

  ```json
  "files": [
    { "from": "out/client/client.wasm", "to": "share/9rooms/client/" },
    { "from": "out/client/client.js",   "to": "share/9rooms/client/client.js" }
  ]
  ```

  `from` is relative to the repository root, as the build leaves it (like `programs`): a file, a
  directory — everything in it, with its subdirectories — or a pattern with `*`, `?`, `**`
  (the rules of `sources`, §7).  `to` is relative to the venv.  For a file it is a directory when
  it ends in `/`, otherwise the file's full name; for a directory or a pattern it is always a
  directory, and a pattern keeps the directories from its first wildcard on: `web/**/*.js` with
  `to: share/x` puts `web/a/b.js` at `share/x/a/b.js`.  Without `to` the path in the venv is the
  path in the repository.  A `from` outside the repository, or one that finds no file, ends the
  install before anything is placed; so do two entries that meet at one target.

  **Where a file may go is open; what is there stays** (decided 2026-12-19).  `to` may name any
  place in the venv, `bin/` and `lib/` included — it must be relative, without `..`, and neither
  `env` nor `kontor.env`.  A file that is in the venv already is **never overwritten**, whoever it
  belongs to: with the same sha256 nothing needs saying, with another the install goes on and
  warns, naming the file and the install that placed it.  Two installs that bring the same file
  share it; it goes when the last of them is removed.  The files an earlier install **of the same
  name** placed are its own and are replaced (F68-57).  The name `aiml` cannot be installed: the
  venv's own compiler changes with `aiml venv update` (§10).

  A file is copied with the rename of F68-12, `0755` if the source is executable by its owner,
  else `0644`; missing directories are created.  Every placed file goes into the record (F68-56),
  one by one, so `remove` deletes exactly those — and the directories that became empty by it, up
  to the venv's own — and an update replaces them.  `files` alone is enough for an install (a tool
  may be only data); without programs or libraries the build runs only when `configs` names what
  makes the files — static data needs none.  F68-55's RUNPATH check and F68-58a's `ldd` do not
  apply.
- **F68-55** **The copies are relocatable.**  A program placed in `bin/` gets
  `RUNPATH $ORIGIN/../lib`, a library in `lib/` gets `RUNPATH $ORIGIN` — as F68-1 does for the
  compiler, and for the same reason: `. <venv>/env` is for people, a binary must run without it.
  Paths of the build host that the build left behind stay **after** `$ORIGIN`.  The install
  **checks and does not patch** — rewriting somebody's binary behind their back is not an
  install's business — and it checks only a copy that **needs the venv's runtime**: cosmos'
  `librt_shim.so` needs libc and nothing else, and a warning about that would teach people to
  ignore warnings.
- **F68-56** **The record.**  `lib/aiml/aiml.installed.json` holds, per name: `source`
  (`git:<url>` / `path:<dir>` / `kontor:<url>`), `commit`, `version`, and the list of files placed
  (relative to the venv).  `list` prints it; `remove <name>` deletes exactly those files, its
  package directory and its table entry — and nothing else.  Written with the rename of F68-12.
  The file **comes into being with the first install**: a venv that installed nothing has the
  layout of §1 unchanged, down to the file count — ufo's `tests/venv_layer.sh` checks a venv layer
  against exactly four paths, and §6 must not add a fifth to every venv.
- **F68-57** **Installing again is the update.**  The same name at the same commit with the same
  file list is a no-op (it says so and exits 0).  A different commit replaces: the old files are
  removed first, so a renamed program leaves nothing behind.
- **F68-58** `install` **does not touch the system, and brings the libraries itself**
  (revised 2026-11-26).  No apt run as root, no `/etc`, no `sudo` — but a tool that needs system
  libraries no longer needs a base image that has them.  It pins them as `apt_packages` in its
  project (cosmos: libldap, xmlsec1); its build fetches them into the build cache (F68-100, the
  user's own cache, no root), and the install places every shared library a built program or
  library **loads from that cache** into `<venv>/lib/` (F68-58a).
- **F68-58a** **Which libraries.**  After the build, the install asks the loader which libraries
  each placed program and library resolves (`ldd`), and copies those whose path lies inside the
  build cache (`<venv>/__exodus_cache`, F68-2) into `<venv>/lib/` under the name
  the program asks for (its SONAME), the real file, not the link.  A library the loader finds
  in the system stays the system's.  The loader and libc (`ld-linux*`, `libc.so.6`, `libm`,
  `libpthread`, `libdl`, `librt`) are never copied: they belong to the system's loader, and a libc
  that does not match it does not start.  The copies are files of the install: the record
  (F68-56) lists them, `remove` deletes them, and an update replaces them.  A file of that name
  that another install placed already stays and is shared; one that a different install placed
  with **different bytes** ends the install naming both tools.  With F68-55's
  `RUNPATH $ORIGIN/../lib` the program finds them in the venv, also on a machine without the
  cache.  No `ldd` (a libc without it) → nothing is copied, and the install says so in one line.
- **F68-59** The installed tools travel **with the venv**: `push:` of the venv stage (F68-40) and
  `ufo layer apply` (F68-41) carry `bin/`, `lib/` and the two tables, so a venv layer is a
  toolbox, not just a compiler.

### 6.1 kontor as a source

kontor keeps `/exodus/<name>/<version>/` — the `exodus.json` manifest and one `package` blob —
and that is where these tools are published (cosmos `doc/spec/111` §111.9).  `--kontor <url>`
fetches from there instead of cloning, so a machine needs no git server and no account to get the
toolbox: the venv, and a URL.

- **F68-60** **What kontor carries is source** (decided 2026-10-31).  The `package` blob is a
  reproducible source archive — ufo's `scripts/package.sh` writes one, the same bytes for the same
  sources — and the install builds it exactly as `--git` would (F68-53).  Not binaries: kontor's
  path has `<name>/<version>` and no place for an architecture, and a venv that can build is the
  whole point of F68-22.  A binary channel would need a word for the architecture first, and
  nothing here invents one.
- **F68-61** **The version.**  `--version <v>` names it.  Without it, `GET <url>/api/v1/graph`
  says which version of that project is the newest and that one is taken — the same answer kontor
  gives its own dependency graph, so nobody has to keep a list of versions by hand.
- **F68-62** **The fetch is the runtime's own HTTP client**, not a second one and not an external
  program: `GET <url>/exodus/<name>/<version>/exodus.json`, then the `package` blob streamed into
  `<venv>/__aiml_cache/venv_tools/<name>/kontor-<version>/package.tar.gz` (F68-52 — the venv's
  cache, not its layout).  The manifest is asked for because it says whether that version is there at all; what it
  contains is not read here — what gets built is the archive, and what gets installed is said by
  the archive's `aiml.tool.json` (F68-54).  kontor keeps whatever the publisher PUT under that
  name, and for a repository with many configurations and no `exodus.json` (cosmos) that is its
  `aiml.tool.json`.  Anything but `200` ends the install naming the URL and the status.  The archive must
  unpack to **exactly one directory**; that directory is the tree that gets built.  An archive
  that unpacks into several top-level entries is refused rather than guessed at.
- **F68-63** **A token when the instance wants one.**  kontor's `anonymous` role is `reader` by
  default, so reading usually needs nothing; an instance that must not be read without a token
  sets `auth.anonymous: none` (decided 2026-11-26: this stays the instance's configuration, not a
  default of kontor or of `install`).  Where a token is needed, `$KONTOR_TOKEN` becomes an
  `Authorization: Bearer …` header — set in the request, never as an argument, because arguments
  are readable in `/proc` for anyone on the machine.  The token goes **only to kontor**: a request to any other host — the apt mirror, Launchpad
  (F68-100a, F68-156), GitHub (§10), `AIML_DEB_URL` — carries none, and a redirect away from
  kontor's origin drops it (spec/32_2 §2.3a).  Until 2026-12-19 `aiml build` sent it along with
  its Launchpad fetches; a token that was set during such a build should be rotated.
- **F68-64** **From there it is §6.**  The unpacked tree needs its `aiml.tool.json` like any other
  (F68-54), is built with `configs` or `--all` (F68-53), and places the same files in the same
  places.  A kontor install and a git install of the same version differ in where the tree came
  from, in nothing else.
- **F68-65** **The record** says `source: kontor:<url>` and, as the commit, `sha256:<digest>` over
  the package bytes: that digest is to kontor what a commit is to git — the one thing that says
  *which* bytes were built.  Installing the same digest again is the no-op of F68-57; `list` shows
  it and does **not** call it unreproducible, because those bytes can be fetched again.
- **F68-66** **`install --all --kontor <url>` installs the whole toolbox.**  Every project in
  kontor's graph, each at its newest version.  A project whose archive has no `aiml.tool.json` is
  **skipped with a line** — kontor is a repository for exodus projects, not a list of aiml tools,
  and a 9rooms in there must not stop the install of cosmos.  A build that fails is a failure, and
  the command ends non-zero after reporting; the closing line counts installed, skipped and
  failed.
- **F68-68** **`install --all --path <dir>` installs every tool in a directory.**  `<dir>` itself,
  if it carries an `aiml.tool.json`; otherwise each directory directly inside it, sorted by name,
  that carries one — the local counterpart of F68-66, for a checkout of several tool repositories
  next to each other.  A directory inside it without `aiml.tool.json` is skipped with a line.  Each
  tool is installed as `install <name> --path <its directory>` (F68-50) under the `name` of its
  `aiml.tool.json`; a failure is reported and the next tool is installed, and the closing line
  counts installed, skipped and failed (exit 1 when one failed).
- **F68-67** **What this is not.**  No signature is checked: whoever may write to that kontor
  decides what its name serves, and TLS is what protects the way there.  No mirror list, no
  downgrade protection, no "latest" that moves — `list` records the digest that was installed, and
  that is how you can tell afterwards what you have.

### 6.2 Every tool is built, none is interpreted (decided 2026-10-31)

- **A tool that was only ever run by the compiler gets an `exodus.json`.**  kontor had none; it
  was started as `aiml kontor.aiml -- 8081 ./data`, so there was no program to place and §6 could
  have installed it as a package only.  The owner's decision is the simple one: kontor becomes an
  ordinary project and is built ahead of time, like ufo and cosmos.  A manifest therefore has no
  `entry:` and `install` writes **no launchers** — `bin/` holds programs, not scripts that start a
  compiler.  Nothing in a venv is interpreted at run time.
- **The three repositories say what they install, and are built out of a venv.**  cosmos, kontor
  and ufo each carry an `aiml.tool.json`, and each `exodus.json` takes its compiler from `$AIML`
  and its runtime from `$AIML_VENV/lib` (F68-23) — cosmos too, with the consequence the owner
  accepted on 2026-10-31: **cosmos no longer builds without an active venv** (`. <venv>/env`),
  because an absolute path into somebody's build tree is exactly what F68-23 exists to end.
  Before that, installing ufo straight from its remote refused, naming the missing manifest
  (proved by hand on 2026-10-31 against `github.com/Pymann/ufo`: the clone works, the manifest was
  what was missing).

Tests: `tests/venv/run.sh` (install from a local path and from a git repository made on the fly;
the manifest's three kinds and its `configs`; RUNPATHs of the copies; the record, `list` and
`remove`; installing the same commit twice; a different commit replacing; a missing manifest, a
wrong `name`, a failing build, a missing `git`; nothing fetched into the venv).  §6.1 against
`tests/venv/kontor_stub.aiml` — kontor's three routes served by aiml itself, so the test needs no
kontor: a version named and a version found through the graph, the digest in the record, the
no-op on the same digest, `--all` with a project that is no tool, a 404 and an archive with two
top-level entries.

### 6.3 Publishing to kontor — `aiml venv publish` (decided 2026-11-25)

The way into kontor for what §6.1 takes out of it.  Before, a tool went there through a script of
its own repository (ufo `scripts/publish.sh`, cosmos `tools/kontor_publish.sh`); every aiml tool
can now be published the same way, from the venv it is built with, without a script in between.

```
KONTOR_TOKEN=… aiml venv publish [<name>] [--path <repo>] --kontor <url> [--overwrite]
```

- **F68-70** **The repository says what it is**, in the same `aiml.tool.json` as for `install`
  (F68-54); for publishing, `name` **and** `version` are required.  `--path` is the repository's
  root (default: the current directory).  A `<name>` given must be the manifest's.
- **F68-71** **Two PUTs, in kontor's order.**  `PUT <url>/exodus/<name>/<version>/exodus.json`,
  then `PUT …/package` (kontor takes no package without a manifest).  The manifest is the
  repository's `exodus.json` where there is one, otherwise its `aiml.tool.json` (cosmos: many
  configurations, no `exodus.json`).  Where both exist they must say the same name and version —
  kontor files the package under the manifest's, `install` checks the archive's.  The requests
  are the runtime's own HTTP client (F68-62), TLS as there: a private CA via `AIML_WSS_CA`.
- **F68-72** **The package is what git tracks, committed.**  `git ls-files` decides what goes in
  (build trees, caches and run data stay out without a list of exclusions); a repository with
  uncommitted changes to tracked files is **refused**, because a published version cannot be
  replaced (F68-73) and must be something one can name afterwards.  `aiml.tool.json` and the
  manifest must be tracked.  The archive unpacks to **exactly one directory** `<name>-<version>/`
  (F68-62) and is **reproducible** — sorted, mtime 0, owner 0:0, `gzip -n` — so the same commit
  gives the same digest on every machine.  It is staged under `<venv>/__aiml_cache/venv_publish/`,
  never in the venv's layout (F68-52).  `git`, `tar` and `gzip` come from `PATH`; missing → exit 1, named.
- **F68-73** **A published version is not overwritten.**  Before anything is sent, `publish` asks
  for `…/package`; `200` ends it („already in kontor — raise the version").  kontor enforces the
  same on its side: once a version's package is there, a PUT of its manifest or package is `409`
  (kontor `README`), so neither a second `publish` nor a hand-made `curl` replaces bytes that
  somebody may have installed.  A half publish (manifest there, package not) can be repeated.
  A version kontor **deleted** (a tombstone, `GET` answers `410`, kontor FW-47) is refused the
  same way, with its own reason („was deleted — a deleted version number is not reused"):
  kontor keeps the number from being given out again.
- **F68-74** **The token.**  `$KONTOR_TOKEN`, a kontor token with the role `writer`, becomes the
  `Authorization: Bearer` header as in F68-63 — never an argument.  Without one, `publish` refuses
  before it touches the network; a `401`/`403` is reported with kontor's own message.
- **F68-75** **What this is not.**  No build before the upload (that is CI's business and the
  install's, F68-64), no signature, no automatic publish from CI (decided 2026-11-25: by hand for
  now).  Reading is the instance's affair: a kontor whose `anonymous` role is `none` needs
  `$KONTOR_TOKEN` for `install --kontor` too (F68-63); a tool without a token is installed with
  `--git`.
- **F68-76** **An admin may overwrite** (decided 2026-11-25, kontor `doc/spec/web_ui.md`
  FW-47a).  `--overwrite` skips the refusal of F68-73 for a version that is there (`200`) or was
  deleted (`410`) and sends both PUTs anyway; **kontor** decides.  It replaces them only for a
  token with the `admin` right and answers everyone else `409` as before — `publish` then names
  the admin right instead of F68-73.  The line says `replaced` instead of `published`.  The flag
  belongs to `publish` alone (anywhere else it is a usage error), and it changes nothing about
  F68-72: what goes out is still one committed state.  A venv that installed the old bytes keeps
  them; its record (F68-65) names their digest, so `list` shows which one it has.

Tests: `tests/venv/run.sh` §6.3 against `tests/venv/kontor_stub.aiml`, which also takes kontor's
two PUTs (with a token, and `409` for a published version): no token, a wrong token, a wrong name,
`exodus.json` and `aiml.tool.json` disagreeing, uncommitted changes, the files where `install`
looks, one tree of tracked files only, the digest in the line, nothing staged in the venv, a second
publish refused with the bytes unchanged, `--overwrite` refused for a writer and done for an
admin (F68-76), `--overwrite` on `install` refused, a deleted version refused with its reason and
written again by the admin, the next version beside it, and an install of what was published.

## 7. Building — `aiml build` (decided 2026-11-25)

A tool used to be built by exodus, a Python build tool, so a venv that could install had to have
Python and exodus next to it.  What an aiml **tool** needs from it is two steps — compile the entry
file, link the objects — and those the compiler does itself.  Since 2026-11-26 `aiml build` also
does what exodus did for **aiml itself**: it fetches the pinned apt packages (§7.2) and git
packages (§7.3), compiles C and C++ sources and archives static libraries (§7.4), so the
compiler, its runtime and its wasm32 runtime build from their own project files without exodus
and without Python.

```
aiml build [-c <config.json>]… [--all]
```

- **F68-80** **The configuration is the one the projects already have.**  An exodus project file
  (`"$schema": "exodus.project.config-1.0"`) is read as it is, so cosmos, kontor and ufo keep
  their files and their names.  Without `-c` the file is `./exodus.json`; `-c` may be given more
  than once and builds in that order; `--all` builds every `*.json` in the working directory that
  carries that `$schema`, in the order of F68-199.  Every path in it is relative to the **working
  directory** (exodus' `source_root: "."`), also for a file in a subdirectory
  (cosmos `runtime/exodus-rt.json`).
- **F68-81** **What is read**: `name`, `output_type` (`executable`, `shared_lib`, `static_lib`,
  `wasm`), `sources` (`.aiml` and C/C++ files and glob patterns of them — `**` matches any number
  of directories, as in exodus; a pattern that matches nothing adds nothing, as in exodus; a
  path that is not there, a pattern in `__exodus_cache` that matches nothing and a configuration
  left with no source at all are errors — and `.o`
  files taken as they are), `compiler.name`,
  `search_paths` (`-I`) and `defines` (`-D`) as exodus passed them, `linker.name` (default `cc`,
  `ar` for `static_lib`), `linker.flags`, `linker.libraries`, `linker.library_paths`,
  `linker.rpath` (default `true`), `linker.script` (`-T`), `linker.map_file` (`-Wl,-Map=`),
  `artifact_in_cwd`, `asset_directories`, `env`, `apt_packages` (§7.2), `git_packages` (§7.3),
  `version`, `license`, `pre_compilation`, `pre_linkage` and `post_linkage` (F68-87).  For C/C++
  sources also `compiler.flags`, `compiler.lang_standard`, `optimization`, `debug`, `warnings` and
  `werror` (F68-111).  For an `.aiml` source exodus passed none of these on, so they do not reach
  the aiml compiler — except `defines`, which since 2026-11-29 reach every `.aiml` compile as
  `--define <name>=<JSON value>` (spec/72 F72-1); the optimization level of `.aiml` code comes from
  the command line, `aiml build -O<n>` (spec/70 F70-104).  `jobs` and `-j <n>` set how many compiles run at once (F68-112).  Every other
  field (`misra_*`, `clang_*`, `architecture`, `src_pattern_for_headers`, …) is read by no build
  step and ignored.  `compiler.version` and the `version` of each `dependencies` entry are read as
  pins (§7.5, F68-114), its `name` orders `--all` (F68-199); the rest of `dependencies` is not used by
  the build.
- **F68-82** **What is refused, by name** (revised 2026-11-26): `conan_packages` that are not
  empty, a hook that is no `.aiml` file (F68-87), and a source that is neither `.aiml`, `.o`, nor
  C/C++ (`.c`, `.cc`, `.cpp`, `.cxx`).  A build that silently skipped them would build something
  else; the message names the field.  `apt_packages` (§7.2), `git_packages` (§7.3), C/C++ sources
  and `output_type: static_lib` (§7.4) and paths into `__exodus_cache` (F68-101) were refused
  until 2026-11-26 with „needs exodus" and are built now.
- **F68-83** **Compile**: for each `.aiml` source,
  `<compiler> <source> -o <build>/<source without .aiml>.o [--asset-roots=<dirs>]` with
  `<build> = out/<name>/` (exodus' `build_root`).  The compiler writes the objects of the modules
  the source imports next to that object (`<dir>_<file>_aiml.o`).  Before the first hook the build
  directory is cleared of everything but the objects the last build recorded (F68-197), so every
  `.o` in it belongs to this build and **all of them are linked**.  A configuration with C/C++
  sources keeps its build directory (F68-112); its `.aiml` sources compile into `<build>/aiml/`,
  which is cleared the same way and all of whose objects are linked.
- **F68-84** **Link**: `<linker> <objects> -o <output> [-shared] <linker.flags>
  -L<path>… [-Wl,-rpath,<path>]… -l<lib>…`, in that order, as exodus did — so a RUNPATH that
  starts with `$ORIGIN` from `linker.flags` stays first (F68-55).  An rpath entry containing `:`
  goes through a colon-free alias (F68-102).  The output is `<name>` (`lib<name>.so` for
  `shared_lib`, `lib<name>.a` for `static_lib` (F68-113), a `lib` prefix not doubled) in the
  working directory with `artifact_in_cwd`, else in `<build>`.  `linker.script` adds
  `-T<script>` and `linker.map_file` `-Wl,-Map=<file>` after the flags.  The linker stays an external program — `g++`/`cc`, whatever `linker.name`
  says — and missing → exit 1, named.
- **F68-85** **Placeholders** are those of F68-23 and `__exodus_cache` (F68-101), nothing else:
  `$AIML_VENV`, then `$AIML`, in every source, compiler/linker name, flag, path and `env` value; `$ORIGIN`
  reaches the linker as those seven characters.  An unresolvable placeholder ends the build naming `. <venv>/env`.  `env`
  is set for the compile and the link.
- **F68-86** **No shell.**  Every command is run with its arguments as given (the `runProg` of
  §6), so nothing in a configuration is interpreted.  Each command is printed before it runs.
  Exit 0 when every configuration built; otherwise the first failure ends the build with exit 1,
  naming the configuration.
- **F68-87** **Hooks are aiml, run by the JIT.**  exodus' hooks were Python modules whose
  `run(config)` it imported; here a hook is an `.aiml` file, run as
  `<compiler> <hook.aiml>` (JIT, no `-o`) in the working directory: `pre_compilation` before the
  first compile, `pre_linkage` after the last compile and before the link, `post_linkage` after a
  successful link (new — exodus had none).  The hook sees the configuration's `env` and
  `AIML_BUILD_STAGE` (`pre_compilation` / `pre_linkage` / `post_linkage`), `AIML_BUILD_CONFIG`
  (the configuration file), `AIML_BUILD_NAME`, `AIML_BUILD_DIR` (the object directory, F68-83)
  and `AIML_BUILD_OUTPUT` (the linked file, F68-84).  A hook works on files and does **not**
  change the configuration: what a Python hook did to `config` in memory has no counterpart, and a
  build whose inputs are rewritten by a script while it runs could not be read from its file.
  Its exit code is the hook's verdict: non-zero ends the build, naming the hook and the stage.
  A hook that is named but missing is an error (exodus skipped it silently, and a stamp that was
  never written then looks like a stamp that was).  A `.py` hook is refused with „port it to an
  `.aiml` hook" (F68-82).

### 7.1 A browser build — `output_type: wasm` (2026-11-25, proposed)

A browser client (cosmos' web client, kontor's web UI) is an aiml program compiled for wasm32
and linked by emscripten against the wasm32 runtime of §8.  exodus did that; `aiml build` does
it the same way, so the last exodus project files of the tools (cosmos `exodus-client.json` and
its wasm tests) build without exodus too.

- **F68-88** **Compile and link as exodus did.**  Each `.aiml` source is compiled with
  `--target wasm32 --emit-main` to `<build>/<source>.ll` (LLVM IR — emcc does not link native
  objects); the imports' IR lands next to it (`<dir>_<file>_aiml.ll`), and every `.ll` in the
  build directory is linked, like the `.o` of F68-83.  A native `.o` source is refused.
  The linker is `linker.name`, else `$EMCC`, else **`em++`** from `PATH` — the C++ driver, not
  `emcc`: the runtime and the emitted code are C++-ABI, and since emsdk 6.0 `emcc` no longer links
  C++ implicitly.  The link line is
  `<em++> <.ll…> -o <name>.html --preload-file=<asset_directory>… <linker.flags> -L<path>…
  -l<lib>…` — no `-shared`, no `-Wl,-rpath` (a wasm module loads nothing at run time).  The
  output is `<name>.html`, and em++ writes `<name>.js` and `<name>.wasm` beside it, in the working
  directory with `artifact_in_cwd`, else in `<build>`.  The runtime is named like any library:
  `"library_paths": ["$AIML_VENV/lib/wasm32"], "libraries": ["aiml_wasm"]` (F68-94 puts it
  there), with the flags of F68-92.  Hooks (F68-87) run as for a native build.
- **F68-89** **One emsdk.**  When a library path holds `libaiml_wasm.a` **and** its
  `emsdk.version` (F68-90), the build asks the linker for `--version` before compiling anything;
  another version ends the build naming both („built with emsdk 6.0.12, but emcc is 4.0.1 —
  activate emsdk 6.0.12").  An archive and an emcc of different versions do not link reliably
  (§8), and a mismatch found by the linker an hour later names neither.  A linker that cannot be
  run ends the build the same way, naming `$EMCC`.  The emsdk is the environment's
  (`. <emsdk>/emsdk_env.sh`, or `$EMCC`) or a `git_packages` entry of the configuration (§7.3,
  since 2026-11-26) whose path `linker.name` names — aiml's own `exodus-wasm-runtime.json` pins
  emsdk that way.
- **F68-89a** **The emsdk's clang must be able to read the compiler's IR** (decided 2026-12-03).
  F68-88 hands emcc LLVM *text* IR, which emcc compiles with the emsdk's own clang.  Text IR is
  not backward compatible: a clang whose LLVM major is **older** than the compiler's cannot parse
  what the compiler prints — on masterv2 (compiler LLVM 23) emsdk 3.1.74's clang 20 rejected
  `ptrtoaddr`, the new hex-float spelling (`f0x…`) and `captures(none)`.  So the pinned emsdk's
  clang must be of the compiler's LLVM major **or newer**; a newer reader parses older IR (the
  same way emsdk clang 20 read v1's LLVM-18 IR).  masterv2 therefore pins emsdk 6.0.12 (clang on
  LLVM 24), not 3.1.74.  CI enforces it: right after the wasm32 runtime builds, it emits each
  `tests/wasm_tests.list` entry as `--target wasm32` `.ll` and compiles it with the pinned emsdk's
  clang (`-c`, no link), so a writer/reader LLVM-major mismatch fails in seconds rather than in a
  shipped wasm release — the gap F68-89 could not see, since it only compares the runtime archive's
  emsdk to the emcc, not the emsdk's clang to the compiler.  When the LLVM major moves
  (TEST_SUITES.md §4.2) the emsdk pin moves with it.

### 7.2 apt packages — `apt_packages` (decided 2026-11-26)

What `exodus pkg install` and `tools/ci/fetch_pinned_debs.py` did for the pinned Ubuntu packages,
the build does itself, before anything is compiled — in the user's own cache, without root.

- **F68-100** **The cache is exodus'.**  An entry `{ "name", "version", "arch", "digest",
  "required" }` is a `.deb` at `<cache>/apt/<name>/<arch>/<version>/_download/` and its unpacked
  content at `…/payload/`.  `<cache>` is `<venv>/__exodus_cache` for an aiml in a venv (F68-2),
  else `$EXODUS_CACHE`, else the active venv's `$AIML_VENV/__exodus_cache`, else `<working
  directory>/__exodus_cache` — the layout exodus fills, so either tool uses what the other fetched.  A package whose
  `payload/` exists next to a `.deb` with the pinned digest is used as it is, nothing is fetched.
- **F68-100a** **Fetching** (every package not present, before the `pre_compilation` hook):
  `apt-get download <name>:<arch>=<version>` in `_download/` where `apt-get` is on `PATH` — it reads
  the mirror index and needs no root; when it finds nothing (Ubuntu drops superseded point
  releases from the index), the permanent copy `<base>/<name>_<version>_<arch>.deb`, then
  `…_all.deb`, with the runtime's own HTTP client (proxy from the environment, redirects).  The
  version in the file name is without its epoch (`1:18.1.3-1ubuntu1` → `18.1.3-1ubuntu1`).
  `<base>` is `$AIML_DEB_URL`, else `https://launchpad.net/ubuntu/+archive/primary/+files`.  The
  `.deb` is unpacked with `dpkg-deb -x`, else (no dpkg) with `ar x` and `tar -xf data.tar.*`.
- **F68-100b** **The digest decides.**  The sha256 of the `.deb` must be the pinned `digest`; a
  different one ends the build naming both sums — nothing unverified is unpacked.  A fetch goes
  to a directory of its own and replaces the cached entry only once it is verified and unpacked:
  a cached entry whose `.deb` is not the pinned one is fetched again, and if that fails the build
  ends and the cache is **left as it was** (exodus' cache holds such entries; they are not this
  build's to delete).  An entry without `digest` is used, and one line names the sum to pin.
  The build **does not write its configuration** (`exodus pkg install` wrote `digest` back): a
  build whose file changes under it could not be read from that file.
- **F68-100c** **`required: false`**: a package that cannot be fetched is skipped with a line.
  A required one ends the build, naming the package and every place it looked.
- **F68-100e** **kontor last, content-addressed.**  A third-party pin — apt.llvm.org's dated LLVM
  snapshots above all — drops out of both the mirror index and Launchpad's Ubuntu archive once a
  newer snapshot supersedes it.  So after the mirror and the archive, and only for a pin that
  carries a `digest`, the build asks kontor's generic store at `generic/apt/<name>/<arch>/<sha256>.deb`
  when `AIML_KONTOR_URL` (or `KONTOR_URL`) is set: a release once fetched the `.deb` from upstream
  and seeded kontor with it, a durable copy every later build can read.  This download — and no
  other of the build — carries `KONTOR_TOKEN` (F68-63) and verifies kontor's CA (`AIML_WSS_CA`); the sha256 the key names is the pin's
  own digest, so a wrong blob cannot pass F68-100b.  This is what lets `aiml build` provision a
  frozen toolchain with no exodus and no apt.llvm.org.
- **F68-100d** **Links across packages.**  A `-dev` package's `libfoo.so → libfoo.so.1` points into
  its runtime package, which is unpacked into another payload, so the link is broken.  Once every
  package is present, a broken link in a payload of the configuration whose target's file name is
  a file in another of its payloads is made to point there (absolute); one whose target is in
  none of them is removed, with a line naming it — the runtime package is missing from the
  configuration (exodus' rule).
- **F68-100e** **Paths are the configuration's.**  The `search_paths` and `library_paths` that
  name payload directories are written in the configuration (`exodus pkg install` put them
  there); the build adds no path of its own, and it resolves no `Depends:` — the configuration
  pins every package it needs, so two builds of one file fetch the same packages.
- **F68-101** **`__exodus_cache`** in a source, a compiler or linker name, a flag, a path or an
  `env` value becomes the absolute `<cache>`, as exodus' `_expand_cache` did.  It may also name a
  file of a git package (F68-107): the packages are fetched before the sources are looked up.  The
  object of such a source lies in `out/<name>/` under its absolute path.
- **F68-102** **A colon in an rpath.**  Debian versions with an epoch put a `:` into a cache path
  (`…/libllvm18/amd64/1:18.1.3-1ubuntu1/…`), and `:` separates RUNPATH entries.  Such a
  `library_paths` entry gets the alias `<cache>/rpath/<its path below the cache, ':' written as
  %3a>`, a symlink to the real directory, and the rpath takes the alias.  A colon path outside the
  cache cannot be aliased and is left out of the rpath with a line.
- **F68-102a** **The rpath is absolute.**  Every rpath entry (the plain one and the colon alias) is
  made absolute.  `aiml venv` fills a venv's `lib/` by resolving the binary's RUNPATH with `ldd`,
  and a tool run from any directory but the checkout cannot resolve a relative `__exodus_cache/…`
  entry: the library would be silently left out of the venv and the venv's aiml would fail to load
  it.  (The release bundle is independent of this: `aiml package` re-points every rpath to
  `$ORIGIN`.)

### 7.3 git packages — `git_packages` (decided 2026-11-26)

- **F68-105** **Where.**  An entry `{ "name", "repo", "ref", "digest", "setup_commands",
  "required" }` is a clone at `<cache>/git/<name>/<commit>/`.  With a `digest` (a commit) whose
  directory exists, nothing is fetched.  Otherwise `git clone --depth 1 [--branch <ref>] <repo>`
  (`ref` `HEAD` or empty: the default branch); when a `digest` is pinned and the clone is at
  another commit, `git fetch --depth 1 origin <digest>` and `git checkout --detach <digest>`
  follow, and a commit that cannot be fetched ends the build naming both.  Without `digest` one
  line names the commit to pin.  `git` comes from `PATH`; missing → named.
- **F68-106** **`setup_commands`** run in the clone, in order, each an argv without a shell
  (F68-86) — after the clone, and again in a later build only while they have not all succeeded
  once (a marker `.aiml_setup_done` in the clone says they have).  A failing command ends the build
  naming it (`required: false`: the package is skipped with a line).
- **F68-107** **`current`.**  `<cache>/git/<name>/current` is a link to the commit directory, so a
  configuration says `__exodus_cache/git/emsdk/current/upstream/emscripten/em++` without the
  commit (exodus' link).
- **F68-108** Git packages are fetched after the apt packages and before the `pre_compilation`
  hook, in the order given.

### 7.4 C and C++ sources, static libraries (decided 2026-11-26)

- **F68-110** **Sources** with the extension `.c`, `.cc`, `.cpp` or `.cxx` are compiled with
  `compiler.name` (default `cc`) to `<build>/<source path, extension replaced by .o>`.
- **F68-111** **The compile line is exodus':**  `<compiler> <compiler.flags> -c <source> -o <object>
  -MMD -MP [-std=c++<lang_standard> | -std=c<lang_standard>] -O<optimization> [-g] -W<w>…
  [-Werror] -I<search_path>… -D<define>…`, with exodus' defaults (`optimization` `"0"`, `debug`
  true, `warnings` `["all", "extra"]`, `werror` false).  `-std` is `c++…` for `.cc`, `.cpp`,
  `.cxx` and `c…` for `.c`.
- **F68-112** **Incremental and parallel.**  A configuration with C/C++ sources keeps its build
  directory.  An object of a C/C++ source is compiled again when it is missing, or older than its source, than the
  configuration file, than the compiler (when `compiler.name` is a path), or than a file its
  `.d` names, or when a file the `.d` names is gone; otherwise one line says it is up to date.
  `-j <n>` (or `jobs`; default 4, as exodus) compiles run at once.  A failure stops none of the
  other compiles; then nothing is linked and the build ends naming every source that failed.
  The same jobs compile the `.aiml` sources (F68-196).  The link takes the sources' objects in
  source order, then the objects of `.aiml` sources (F68-83).
- **F68-196** **`.aiml` compiles in parallel**, as exodus starts them: the `.aiml` sources of a
  configuration compile at once, each by a compiler process of its own, `-j <n>` (or `jobs`;
  default 4) at a time.  A program is usually ONE source with many
  imports, so the jobs reach the imports too: `aiml <file> -o <output> -j <n>` compiles the
  imports of the file `n` at a time, each in a forked process, then the file itself.
  `aiml build` divides its jobs between the sources (`jobs / sources`, at least one each) and
  hands the share down as `$AIML_JOBS`, not as an option: an older compiler ignores it.  Objects,
  `.d` file, messages and their order are the same for every `n`; the messages of an import
  appear when all imports are compiled.  An import that fails, or whose process dies, is named
  and fails the compile.  Without `-j` and `$AIML_JOBS` a direct `aiml <file> -o …` compiles one
  import after the other, because the build tool above it (exodus) runs its own jobs.  `-j` changes
  nothing for a program run by the JIT.  Test: `tests/parallel_build/run.sh`.
- **F68-197** **An unchanged `.aiml` source is not compiled again**, as in exodus; one line says it
  is up to date.  Next to its object lies a record (`<source>.o.built`) of all that went into it:
  the compile line (with `-O<n>`, defines and includes), the compiler (path, size, time), the
  configuration file and the `pre_compilation` hook (as in exodus, a hook may write anything), the
  `AIML_*` variables but `AIML_JOBS` and `AIML_CACHE`, every file in the asset directories, the
  source, all its imports and assets by the `.d` file, and the places of `aiml.packages.json`,
  also those where there is none.  Files count by size and time; ANY difference compiles again, so
  also a file or a compiler that is older than before.  The objects of an outdated source and of
  its imports are removed first, unless another source that is up to date shares them, so no object
  of an import that is gone is linked.  No record is written for a source that failed, whose build
  was interrupted, or of which a file changed while it compiled: it compiles again next time.
  Warnings of a source appear only when it compiles.  `aiml build --clean` empties the directory
  first and compiles everything (also C/C++).  Not noticed: a NEW file that an import path would
  now find earlier than the file it found before (spec/21); `--clean` helps.
  Test: `tests/incremental_build/run.sh`.
- **F68-198** **An artifact that is up to date is not linked again**, as in exodus.  A record
  (`out/<name>/<artifact>.linked`) holds the link line, the linker, the configuration file, the
  `pre_compilation` and `pre_linkage` hooks, `env`, the objects, the linker script, the
  `lib<l>.so`/`.a` of the libraries in the library paths, for wasm the bundled assets, `--strip`,
  and the artifact itself; any difference links again.  Hooks before the link run in every build.
  With a `post_linkage` hook (exodus has none) every build links: the hook works on a fresh artifact.
- **The model** is exodus' `tools/build/build.py`: one compiler call per configured source, `jobs` at
  a time; a source is compiled again, with all its imports, when anything it depends on is newer.
  Beyond it: imports use free jobs (F68-196), a file that is older than before counts too, objects
  nobody needs are removed instead of left out of the link with a warning.
- **F68-199** **`--all` builds by dependencies**, as exodus: a configuration comes after the ones
  whose `name` its `dependencies` list; otherwise the order is that of the file names.  Names no
  configuration here has are ignored, a circle is an error before anything is built.  A
  configuration that fails does not keep the others from being built; at the end the failed ones
  are named and the exit code is 1.  `-c` given several times keeps its order and ends with the
  first failure.
- **F68-113** **`output_type: static_lib`** is `<linker> rcs <output> <objects>` with `linker.name`
  (default `ar`; `emar` for wasm32 objects).  The archive is removed first, so a source that left
  the configuration leaves no member behind.  No flags, libraries or rpath — an archive links
  nothing.

Tests: `tests/build/run.sh` — an executable and a shared library from one `.aiml` file that
imports a module (the side object is linked), `-c` several times and `--all` by `$schema`, a
configuration in a subdirectory with paths relative to the working directory, `artifact_in_cwd`
on and off, the RUNPATH starting with `$ORIGIN`, `env` reaching the compiler, an unresolvable
`$AIML_VENV`, each refusal of F68-82, a compile error and a missing linker; the three hooks in
order with their variables, a hook's file seen by the compile, a failing hook ending the build, a
missing hook and a `.py` hook refused; for wasm (F68-88/89) against a stand-in emcc the compile
line, the `.ll` of module and import on the link line, `--preload-file`, no rpath, an emcc of
another emsdk refused, a native object and `git_packages` refused — and, where the CI has emsdk
and the wasm32 runtime, a real build that node runs with the module's output and exit code.
§7.2–§7.4: C and C++ sources with `lang_standard`, defines and include paths, a second build that
compiles nothing, a touched header that compiles its source again, a `static_lib` linked into a
program, `-j`; apt packages from a local archive over HTTP (`$AIML_DEB_URL`): fetched and unpacked
into exodus' layout, the digest checked (a wrong one refused, nothing unpacked), a cached package
not fetched again, a `-dev` link repaired across payloads, an optional package that is not there
skipped, a colon path aliased in the RUNPATH; a git package from a local repository at a pinned
commit with its setup command run once, `current`, and its file used through `__exodus_cache`.
`tests/venv/run.sh` installs with `PATH` free of exodus and Python, `install --all --path` over a
directory of tools (one without `aiml.tool.json` skipped), and a tool whose library comes from an
apt package: the library lands in `<venv>/lib/`, the program runs with the cache deleted, and
`remove` takes the library out again.

- **F68-162** **aiml's own toolchain is pinned** (decided 2026-12-19).  `compiler.name` and
  `linker.name` may name a compiler out of an apt package (F68-101), and the configurations the
  release is built from (`exodus.json`, `exodus2.json`, `exodus-zim.json`) do: g++ 13, binutils,
  glibc, libstdc++ and the kernel headers of Ubuntu 24.04 are `apt_packages` entries with version
  and digest.  The compile line gets the headers by `--sysroot` and `-isystem`, the link line the
  start files by `-B` and the C and C++ libraries by name (`-nodefaultlibs`, `-Wl,-nostdlib`), so
  neither reads the host's `/usr/include` or `/usr/lib`.  The directories of the pinned glibc,
  libstdc++ and libgcc are `-L` flags, **not** `library_paths`: those become rpath entries, and a
  program must load the glibc of the machine it runs on.  gcc's built-in `/usr/bin` paths of `as`
  and `ld` are replaced by `tools/toolchain/pinned-binutils.specs`, which reads `$AIML_BINUTILS`
  from the configuration's `env`; that `env` also carries the `LD_LIBRARY_PATH` of the compiler's
  own libraries.  It cannot hold a directory with `:` in it, so libgmp, libz and libzstd, whose
  versions have an epoch or which every Ubuntu has, come from the host.  Git packages (F68-106)
  are still built with the host's `cc`.

### 7.5 Version pins — `compiler.version` and `dependencies[].version` (decided 2026-11-26)

A tool is built against one aiml and works next to certain versions of its neighbours (ufo,
kontor).  Until now that knowledge lived outside the repository: in a CI variable that falls back
to the newest release, or nowhere.  A green build then proves nothing about the aiml it will meet
in a venv, and an incompatibility is found by whoever runs it next.  The pin belongs into the
build configuration, versioned with the code it describes, and a mismatch must be said at once,
not after an hour of compiling.

```json
"compiler": {
  "name": "$AIML",
  "version": { "ge": "1.0.2.7", "lt": "1.1" }
},
"dependencies": [
  { "name": "ufo",    "version": { "eq": "0.1.0" } },
  { "name": "kontor", "version": { "ge": "0.1.0", "lt": "0.2" } }
]
```

- **F68-114** **No new file, no new format.**  The pin lives in the exodus project file the tool
  already has (F68-80): `compiler.version` for the compiler, `version` of a `dependencies` entry
  for a neighbour.  The format keeps its `$schema` (`exodus.project.config-1.0`): both keys are
  optional, a file without them builds exactly as before.  A key present with a null value is the
  same as an absent one — no pin (exodus writes `compiler.version: null` for an unpinned compiler,
  and that builds, it is not read as an invalid pin).  Only the configuration that builds the
  tool's main program needs a pin; a repository with many configurations (cosmos) pins in that
  one, and the others build unchecked.
- **F68-115** **A range is an object of comparisons**, the keywords of aiml's own comparisons:
  `eq`, `gt`, `ge`, `lt`, `le`.  Several keys hold together (and): `{ "ge": "1.0.2.7", "lt":
  "1.1" }` is a range.  `eq` stands alone — `eq` next to another key is an error, and so is a
  range that admits nothing (`{ "gt": "2", "lt": "1" }`).  A bare string is **not** shorthand for
  `eq`: a pin is always written as what it is.  An unknown key is an error naming it (`"gte"` must
  not become a pin that never applies).
- **F68-116** **Comparison is numeric, segment by segment.**  A version is dot-separated
  non-negative integers; a leading `v` is dropped, so the tag `v1.0.2.7` and `1.0.2.7` are the same
  version.  A missing segment counts as 0: `lt: "1.1"` means below `1.1.0.0`, and `1.0.10` is
  greater than `1.0.9`.  Anything else in a pin (`1.0-rc1`, `latest`, a sha) is an error in the
  configuration; it is not compared as text.
- **F68-117** **The compiler knows its version.**  The release carries it — `aiml --version` prints
  the version the package step was given (`v1.0.2.7`), and the venv's runtime directory carries
  the same line as `lib/aiml.version`, copied by `aiml venv` like `wasm32/` (F68-94).  A build
  from a commit (`git-<sha>`, F68-90's packaging of untagged runs) has **no comparable version**:
  every pin on it counts as a mismatch, with that reason, so a pin is never silently satisfied by
  a build nobody released.
- **F68-118** **A mismatch warns at once and does not stop the build.**  `aiml build` checks the
  pins of a configuration **before compiling anything** (as F68-89 does for emsdk) and writes one
  line per mismatch to stderr, in a fixed form that a host can recognise:

  ```
  aiml: version-mismatch compiler aiml 1.0.3.0 not in {ge 1.0.2.7, lt 1.1} (exodus-cosmosd.json)
  aiml: version-mismatch dependency ufo 0.2.0 not in {eq 0.1.0} (exodus-cosmosd.json)
  ```

  The build goes on and its exit code is unaffected: an incompatibility is a **signal**, not a
  failure — the pin may be stale, and a tool that builds and passes its tests against a newer aiml
  is information, not breakage.  What a host does with the line is the host's: cosmos marks the
  step magenta (spec/62 F62-47).  A dependency is checked against the version installed in the
  active venv (`aiml venv list`); one that is not installed is a mismatch with that reason.
- **F68-119** **exodus reads the same keys.**  exodus' model accepts `compiler.version` and a range
  as `Dependency.version`, with the rules of F68-115 and F68-116, and warns the same way.  Two readers
  of one format must not disagree on what a pin means.

Tests: `tests/build/run.sh` — a configuration whose pin admits the running compiler builds without
a line; one whose pin excludes it builds and prints exactly one `version-mismatch` line; `eq`
with `lt`, an unknown key, an empty range and `1.0-rc1` are each refused naming the key; `v1.0.2.7`
equals `1.0.2.7`; `1.0.10` is greater than `1.0.9`; a `git-<sha>` compiler mismatches every pin.

### 7.6 Variants of one configuration — `extends` and `abstract` (decided 2026-11-29)

Two builds of one program (spec/72 §3: with and without a licence check) differ in a define and a
name.  Copying the whole configuration for that makes two files that drift; a variant says only how
it differs.

- **F68-135** **`extends`** names another configuration, relative to the directory of the file
  that says it.  The other one is read first (and its own `extends` before it), then this file is
  laid over it: an object (`defines`, `linker`, `compiler`, `env`, …) is merged key by key, at
  every depth; everything else — a string, a number, a list such as `sources` or
  `apt_packages` — is **replaced** by this file's value.  A chain is allowed, a cycle is an error
  that names the files.  `extends` and `abstract` themselves are not inherited.
- **F68-136** **`abstract: true`** marks a configuration that exists to be extended.  `--all`
  skips it; `-c` on it is an error (`<file> is abstract — build a configuration that extends it`).
- **F68-137** **One name, one build.**  Two configurations of one `aiml build` call that end up
  with the same `name` are an error before anything is built: both would build into
  `out/<name>/` and write the same artifact.
- **F68-138** **Only `aiml build` resolves `extends`.**  A tool that reads a configuration for
  something else — exodus itself, `exodus pkg install` for `dependencies` — sees the file as
  written; a variant that needs a package of its own therefore names it in the base, or the package
  is installed for both.

Tests: `tests/build_extends/run.sh` (merge of objects, replacement of lists, chain, cycle,
`abstract` with `-c` and `--all`, the same name twice, defines reaching the program).

## 8. The wasm32 runtime in the release (decided 2026-11-25)

A program that runs in the browser is compiled by the same compiler (`--target wasm32`) and
linked by emscripten against `libaiml_wasm.a`, the runtime built from
`exodus-wasm-runtime.json`.  A project that builds a browser client from the release (kontor's
web UI) needs that archive and must know which emsdk made it, because an archive and an `emcc` of
different versions do not link reliably.

```
aiml-<version>-linux-x86_64/
  lib/wasm32/libaiml_wasm.a      the wasm32 runtime
  lib/wasm32/emsdk.version       one line: the emsdk version it was built with, e.g. 6.0.12
```

- **F68-90** The release tarball (and the `aiml-linux-x86_64` CI artifact) carries
  `lib/wasm32/libaiml_wasm.a` and `lib/wasm32/emsdk.version`.  Packaging fails when the archive
  was not built: a release without it is not made.
- **F68-91** `emsdk.version` is the version `exodus-wasm-runtime.json` installs (its emsdk
  `setup_commands`), not a guess: packaging reads it from there.
- **F68-92** The link line a project uses (the one `tools/run_wasm_test.sh` uses):
  `aiml prog.aiml --target wasm32 --emit-main -o prog.ll`, then
  `emcc prog.ll -o prog.js -L<lib/wasm32> -laiml_wasm -fexceptions -sASYNCIFY=1
  -sALLOW_MEMORY_GROWTH=1` plus the project's own `-sENVIRONMENT=…`.
- **F68-93** Packaging proves it: it compiles the one-line program `- call: [sys.exit, 42]`,
  links it against the **packaged** archive (not `out/`) with the line of F68-92 and the emsdk
  named in `emsdk.version`, and runs it with that emsdk's node; the exit code must be 42, like
  the native smoke test.
- **F68-139** *(2026-11-29)* **Libraries that come with the compiler.**  Every directory
  `lib/<name>/` of the aiml repository (today `lib/ui_test/`, spec/44_9 §6.1) is packaged into the
  release as `lib/aiml-builtin/<name>/` (`files` in aiml's own `aiml.tool.json`, §15).  `aiml venv create <dir>` copies
  the `aiml-builtin/` next to the runtime it takes into `<dir>/lib/aiml-builtin/` and enters each
  library in the venv's table as `<name>` with the path `../aiml-builtin/<name>` and the release's
  version — so a program built with the venv writes `- import: "@ui_test/ui_test.aiml"`.
  `aiml venv update` (§10) replaces them with the new release's.  An entry of that name that
  points elsewhere (a tool installed under it, F68-54) is left alone.  A runtime without
  `aiml-builtin/` (a build tree) brings none; there the file is imported by its path.
- **F68-94** `aiml venv create <dir>` copies `lib/wasm32/` along when the runtime it takes has a
  `wasm32/` directory next to it (the release layout and a venv made from a venv), so
  `$AIML_VENV/lib/wasm32` is where a project finds it.  Without one, nothing is copied and
  nothing fails: a venv for native tools does not need it.

Tests: packaging itself (F68-90, F68-91, F68-93) in CI; `tests/venv/run.sh` for F68-94 — a
release-shaped directory with `lib/wasm32/` gives a venv with the same two files, one without it
gives a venv without `lib/wasm32/`.

## 9. Asset packages — `aiml venv asset …` (decided 2026-11-26)

Assets (spec/44_7) that a project does not keep in its own repository — a texture set, a sound
bank, a font family — come into a venv as **asset packages**: blobs in kontor's generic store,
fetched by name and version like a tool (§6.1), and found by every compile and every run of the
project they are named after, without a line in its configuration.

```
aiml venv asset install <name> --kontor <url> --version <v>
aiml venv asset install <name> --path <archive.tar.gz>
aiml venv asset publish <name> --version <v> --path <dir> --kontor <url> [--overwrite]
aiml venv asset list
aiml venv asset remove <name>
```

```
<venv>/assets/<name>/…           one directory per asset package, as its archive has it: the asset
                                 root of the project <name>, and of no other (F68-121)
<venv>/lib/aiml/aiml.assets.json what `asset install` placed, and where it came from (F68-126)
```

- **F68-120** **What an asset package is.**  One `tar.gz` in kontor's **generic** store at
  `<url>/generic/<name>/<version>/<name>.tar.gz` — not `/exodus/…`, because an asset package is
  no project: it has no `exodus.json`, nothing is built from it, and it only carries files.  The
  archive's root **is** the package: `icons/hammer.png` in the archive is
  `<venv>/assets/<name>/icons/hammer.png` (no wrapper directory, unlike F68-62).  It holds
  directories and regular files of the kinds of spec/44_7 and nothing else.
- **F68-121** **A project's package is its asset directory** (revised 2026-12-19; before, every
  package of the venv was in every compile).  A package is named like the project it belongs to and
  lies in `<venv>/assets/<project>/`.  The compiler of the venv (F68-31: found from its own image,
  not from `AIML_VENV`) adds exactly that directory to the roots of `--asset-roots` on every
  compile and every JIT run, when it exists; no other package is looked at.  The project is the one
  of the **working directory**: `name` of its `aiml.tool.json`, else of its `exodus.json` — not of
  the configuration being built, so `exodus-web.json` with the name `client_web` still belongs to
  the project of `exodus.json`.  The name is taken as it is: one that is no package name (F68-122)
  has no package.  Without a project name no package is used, and when the venv has some, one line
  on stderr says so.  The scanner walks the directory recursively, so lookup stays by stem
  (`gl.tex("hammer")`) and the directory a file lies in means nothing to the code; an update
  replaces the package's directory and a removal deletes it, with no file list to keep.  The
  project's own assets and its package are one store: a stem in both is the duplicate error of
  spec/44_7 at compile time.
- **F68-122** **Names are snake_case — every one.**  The package name is `[a-z][a-z0-9]*(_[a-z0-9]+)*`;
  every directory in the archive and every file's stem is `[a-z0-9]+(_[a-z0-9]+)*` (lowercase
  letters and digits in words joined by single underscores: no uppercase, no `-`, no space, no
  leading, trailing or double `_`).  A file is `<stem>.<ext>` with exactly one dot and an
  extension spelled in lowercase as spec/44_7 lists it.  The version is
  `[0-9A-Za-z][0-9A-Za-z.+_-]*`.  The scanner merely warns about and skips an uppercase name
  (spec/44_7); a package with one is **refused as a whole**, naming every offending path, because
  a package that loses files on the way into the store is not the package that was published.
- **F68-123** **No duplicates.**  A stem is unique **per kind** (spec/44_7's stores: texture,
  audio, shader, font, data, mesh) — within the package (`icons/hammer.png` and
  `items/hammer.webp` are two textures `hammer`).  The same stem in two kinds (`golem.png`,
  `golem.ogg`) is allowed, as in spec/44_7.  A duplicate is refused naming both paths; nothing is
  placed.  Two packages may have a stem in common: no compile sees both (F68-121; until
  2026-12-19 it did, and the second package was refused).
- **F68-124** **What else is refused**: an empty package, a symbolic link, a hard link that
  unpacks as a second name, any entry that is not a directory or a regular file, a file whose
  extension is no asset kind (spec/44_7's "warn + skip" is for a project's working tree, not for
  a package), and everything the untar of spec/33_2 §3.7a refuses (an absolute path, `..`).
- **F68-125** **The rules hold when publishing.**  `asset publish` checks F68-122 to F68-124 on
  `--path <dir>` **before it touches the network**, so a package that cannot be installed is never
  published.  The
  archive is reproducible as in F68-72 (sorted, mtime 0, owner 0:0, `gzip -n`), its root the
  directory's content.  A version that kontor has (`GET` answers `200`) is refused as in F68-73 —
  kontor's generic store replaces on `PUT`, so the refusal is the client's — unless
  `--overwrite`.  The `PUT` carries `$KONTOR_TOKEN` as in F68-74 and `X-Checksum-Sha256`, so
  kontor stores exactly the bytes that were checked.  The line names files, bytes and digest.
- **F68-126** **Installing.**  `--kontor`: the blob is streamed into
  `<venv>/__aiml_cache/venv_assets/<name>/<version>/<name>.tar.gz` (F68-52: the venv's cache, not
  its layout), `--path`: that archive is taken as it is.  It is unpacked into a staging directory in
  the same cache, checked (F68-122 to F68-124), and only then moved into place: the new tree is renamed to `<venv>/assets/<name>`,
  the old one, if any, is removed after that — a failed install leaves the old version in use.
  The record `lib/aiml/aiml.assets.json` holds per name `source` (`kontor:<url>` or
  `path:<archive>`), `version` and `digest` (`sha256:` over the archive).  The same name with the
  same digest again is a no-op; another version or digest is the update.  A name that is also an
  installed tool's or that the venv's package table uses is no conflict: assets have a root of
  their own.
- **F68-126a** **It creates `lib/aiml/` if the venv has none.**  `aiml venv create <dir>` makes `lib/aiml/`
  (§1), but a venv unpacked straight from a release tarball does not have it — the archive carries
  `lib/aiml.version`, `lib/aiml-builtin/` and `lib/wasm32/`, not `lib/aiml/` — and that is exactly
  how CI consumes the compiler (fetch from kontor, then its assets).  `asset install` therefore
  creates `lib/aiml/` before it stages the package into it; without this it failed on the
  release-consumed venv, the case §9 exists for.  The other writers of `lib/aiml/` (the package
  table, the install record, the asset record, the release record) create it the same way.
- **F68-127** **`asset list`** prints per package name, version, source, digest and the number
  of files; **`asset remove <name>`** deletes `<venv>/assets/<name>/` and its record.  Neither
  touches the cache.
- **F68-128** **Where the stores point.**  A compiled program (AOT and wasm32) registers its
  assets at start-up (spec/44_7 "Persistent paths"); a file of the project's package is
  registered by its **absolute** path, a project file cwd-relative as before — the venv's files
  do not move with the working directory (F68-188: the venv itself may).  For `output_type: wasm`, `aiml build` preloads the
  project's package under the same absolute path (`--preload-file=<dir>@<dir>`, `<dir>` =
  `<venv>/assets/<project>`), next to the `asset_directories` (F68-88); without such a package
  nothing from the venv goes into the bundle.
- **F68-188** **A venv that moved** (decided 2026-12-19).  A program looks for the package's files
  in the venv it **runs in**: with `AIML_VENV` set and a directory `$AIML_VENV/assets/<project>/`
  there, its assets are taken from that directory; else from the absolute path of F68-128, where
  they were when it was compiled.  So a program built in one venv works after `ufo venv deploy` put
  it into another, and started by hand without the variable it works as before.  Nothing is mixed:
  the directory is there or it is not, and a file missing in it is missing.
- **F68-129** **What this is not.**  No dependency between packages, no "latest" (the version is
  always named), no partial install, and no package shared by several projects: a project sees the
  one that bears its name.

Tests: `tests/venv/run.sh` §9 against `tests/venv/kontor_stub.aiml` (which also serves and takes
`/generic/<name>/<version>/<file>`): publish refused without a token, with an uppercase file, a
`-` in a directory, a double `_`, an unknown extension, a symbolic link, a duplicate stem within
the package — each before anything is sent, the stub's
store unchanged; a published version refused a second time and replaced with `--overwrite`;
install from kontor and from a local archive into `<venv>/assets/<name>/`, the record, the same
digest a no-op, an update without a file of the old version left, a refused archive leaving the
old version in place, `list` and `remove`; and a program that finds a texture and a data asset
of a package by stem, through the JIT and as an AOT program run from another directory, without
`--asset-roots`; the same program in a project of another name, with the name from
`aiml.tool.json`, with a name that is no package name and without a name (one line on stderr); two
packages with a stem in common side by side.  `tests/build/run.sh`: a wasm build preloads the
project's package only, also from a configuration with a name of its own.  F68-126a: an `asset install` into a venv assembled by unpacking the release
tarball (no `lib/aiml/`, as CI consumes it) succeeds and places the record.

## 10. Updating the venv's aiml — `aiml venv update` (decided 2026-11-26)

A venv made from a release (F68-117: it carries `lib/aiml.version`) is brought to the newest
release **of the same major** without being made again: the tools, the tables and the asset
packages stay, the compiler and the runtime change.

```
aiml venv update [--check] [--version <v>] [--github <owner>/<repo>]
aiml venv update --kontor <url> --version <v>
aiml venv update --path <aiml-….tar.gz>
```

- **F68-130** **Where releases come from.**  By default the GitHub releases of `Pymann/aiml` —
  where the CI publishes them (F68-90) — read through the API at `$AIML_GITHUB_API` (default
  `https://api.github.com`, so a host or a test can point elsewhere); `--github` names another
  repository.  The listing carries `$GITHUB_TOKEN` or else `$GH_TOKEN` as a Bearer token when one
  is set (rate limits, a private fork) — only the listing, never a download that may be redirected
  to another host.  `--kontor <url> --version <v>` takes kontor's generic store instead:
  `generic/aiml/<v>/aiml-x86_64-linux.tar.gz`, the venv layout the CI files there; kontor has no
  listing of it, so the version is always named.
- **F68-131** **The major stays.**  The venv's version is the line in `lib/aiml.version`
  (F68-117), its major the first segment.  The candidates are the releases that are no draft
  (pre-releases count: the v2 line is published as pre-releases) whose tag is a version in the
  sense of F68-116 with the same major; the newest wins, compared as F68-116 compares.  Not newer
  than the venv → `up to date`, nothing done.  `--version <v>` names one release — also an older
  one, which is how an update is taken back — and it must have the venv's major: another major is
  a new venv, not an update.  A venv without a released version (made from a build tree, or a
  `git-<sha>` build) is refused without `--version`, which then says which major it gets.
- **F68-132** **Fetched and checked in the cache.**  The asset `aiml-<tag>-linux-x86_64.tar.gz`
  and its `.sha256` are streamed into `<venv>/__aiml_cache/venv_update/<tag>/` (F68-52); the archive's
  sha256 must be the one the `.sha256` names, else nothing is changed and both are named.  It
  must unpack to one directory with `bin/aiml`, `lib/libaiml.so` and a `lib/aiml.version` that says
  the tag; from kontor the venv layout (`bin/`, `lib/`) without a wrapper.  `--check` stops before
  the download and says which release the update would take.
- **F68-133** **What is replaced.**  `bin/aiml` and every file directly in the release's `lib/` and
  `lib/wasm32/` (the runtime, the bundled libraries, `aiml.version`, the wasm32 runtime) are written
  as in F68-12, next to their target and renamed into place — the compiler that runs the update
  is replaced under it without harm.  `lib/aiml/` (the package table and the records), the installed
  tools in `bin/` and their libraries, `assets/` and `env` stay as they are.  The record
  `lib/aiml/aiml.release.json` names the version, the source, the digest and the files; a file the
  previous update placed that the new release no longer has is removed, unless a tool's record
  (F68-56) lists it.  A release file that a tool's record lists **with other bytes** is refused before
  anything is written, naming both (F68-58a's rule).
- **F68-174** **From a file** (decided 2026-12-19).  `--path <file>` takes a package that `aiml
  package` (§15) made, or the form kontor keeps it in, from the disk; nothing is fetched.  If
  `<file>.sha256` lies next to it, it must fit.  The version is the one in the package; a
  `--version` given must be the same.  The major must be the venv's (F68-131); an older version of
  it is taken, since the file was named on purpose.  From there on it is F68-133, and the record
  says `path:<file>`.  It does not go together with `--github` or `--kontor`.
- **F68-134** **Tools are not rebuilt.**  Within a major the runtime keeps its interface, so a tool
  built against the old one runs against the new one; `install <name>` again rebuilds it with the
  new compiler when that is wanted.  The closing line names the old and the new version.

Tests: `tests/venv/run.sh` §10 against `tests/venv/kontor_stub.aiml` as a stand-in for the GitHub
API and kontor: releases of two majors, a draft, a tag that is no version and a newer patch with
two-digit segments; `--check`; the update to the newest of the venv's major with `bin/aiml`,
`lib/aiml.version`, a bundled library and the record in place and the tables, a tool and an asset
package untouched, `aiml --version` saying the new version; a second update a no-op; `--version`
back to an older release removing the library only the newer one had; another major refused; a
wrong `.sha256` refused with nothing changed; a venv without a released version refused, and taken
to a release with `--version`; and an update from kontor's generic store.

## 11. The venv as OCI layers in kontor (decided 2026-11-30)

A release bundle is ~136 MB, and 58 of its 62 files, the bundled third-party libraries (LLVM,
ICU, openssl, …), are the same in two releases in a row.  One tar.gz over everything is one blob,
so kontor's content store could share nothing and every release went up in full.  Measured on
v1.0.2.10 → v1.0.2.11: the libraries are 73 MB of the gzip'd bundle, `bin/aiml` and
`lib/libaiml.so` (with their DWARF) the rest.

```
aiml build [-c <config.json>]… [--strip]
aiml venv publish --oci --kontor <url> [--tag <t>]… [--repo <r>] [--strip]
aiml venv update --kontor <url> --version <v>          (F68-153: the image first)
```

- **F68-150** **Two layers.**  `publish --oci` puts the venv itself into kontor's OCI registry as
  the image `<repo>:<tag>` (`<repo>` default `aiml`, `<tag>` default the line in
  `lib/aiml.version`; `--tag` repeatable, e.g. the commit, the release and `latest`).  Layer `libs`
  holds the files directly in `lib/` named `lib*.so*` that are not aiml's own (`libaiml*`); layer
  `aiml` holds everything else (`bin/`, `lib/libaiml.so`, `lib/wasm32/`, the built-ins, `env`) but
  the venv's two caches, which stay out (F68-2).  The
  libraries change with an apt pin, the rest with every commit.  The token is `$KONTOR_TOKEN`
  (F68-63).
- **F68-151** **Nothing twice.**  A layer is reproducible: entries sorted by path, owner 0:0
  without names, every mtime `$SOURCE_DATE_EPOCH` (else 0), ustar with pax records where ustar
  cannot say it, gzip without a name or a time.  The same files give the same digest on any
  machine.  Every blob is asked for with `HEAD /v2/<repo>/blobs/<digest>` first and only sent
  (`POST …/blobs/uploads/?digest=`) when kontor does not have it; each line of the output says
  `sent` or `there`.  A release whose libraries did not change sends the `aiml` layer and the
  config; a second tag sends nothing but the manifest.
- **F68-152** **`--strip`.**  `aiml build --strip` runs `strip --strip-debug` (`$STRIP`) on the
  executable or shared library it built; `publish --oci --strip` does it on copies of the ELF
  files of the `aiml` layer, the venv stays as it is.  Symbols stay, so `-rdynamic` lookups,
  `dlsym` and backtraces with function names work; DWARF goes (`bin/aiml` 102 → 33 MB,
  `libaiml.so` 104 → 35 MB).  Without the flag nothing is stripped, so builds that need the debug
  information (valgrind gates, a debugger) keep it.
- **F68-153** **Reading it back.**  `update --kontor <url> --version <v>` asks for the image
  `aiml:<v>` first: the manifest, then each layer by its digest, checked against it and unpacked
  in order; a layer already in `<venv>/__aiml_cache/venv_oci_blobs/` with the right digest is not fetched
  again.  No image (404, an older kontor) → the generic bundle of F68-130, as before.  The record
  names the manifest's digest and `(oci aiml:<v>)` in its source.  After that, F68-132's checks
  and F68-133's placing are the same for both.

Tests: run by hand against a real kontor (2026-11-30, v1.0.2.10 then v1.0.2.11, both with
`--strip`): the first publish sent 87.7 MB in three blobs, the second 15.7 MB (`libs` there), the
`latest` tag 0 bytes; `update --kontor` took v1.0.2.11 from the image, and a missing tag fell back
to the generic store.  `tests/package/run.sh` has a kontor with `/v2/`: what is left out
(F68-182), the tags, an update from the image.

## 12. Fetching pinned apt packages — `aiml venv deps fetch` (decided 2026-12-06)

The exodus build cache pins each apt dependency by name, arch, version and sha256.  `exodus pkg
install` downloads them with `apt-get download`, which only finds versions still in the Ubuntu
mirror **index**; Ubuntu drops superseded point releases from the index, so a pinned (older)
version stops resolving.  Exodus itself now falls back to Launchpad's permanent archive, and this
subcommand gives a venv the same capability over the compiler's own HTTP client and sha256, so a
venv's native dependencies can be provisioned reproducibly without a one-off script.

- **F68-154** **What it reads.**  `aiml venv deps fetch [--config <exodus.json>]… [--cache
  <dir>]` reads the `apt_packages` of the named exodus config(s); with no `--config`, every
  `exodus*.json` in the venv.  Each entry's `name`, `version` and `arch` (default `amd64`) and, if
  present, `digest` (a bare sha256) make one pin; the same pin in several configs is fetched once,
  and a digest from any of them is kept.  No config with any `apt_packages` → nothing to do, exit
  0.  The command works on the active venv (F68-3) and fetches into its cache.
- **F68-155** **Where it writes.**  The cache is `--cache`, else `<venv>/__exodus_cache` (F68-2;
  `$EXODUS_CACHE` does not move it).  Each package lands in the layout exodus reads,
  `apt/<name>/<arch>/<version>/{_download,payload}`: the `.deb` in `_download`, its `dpkg-deb -x`
  tree in `payload`.  A complete entry whose `.deb` matches the pin is left as a cache hit; one
  that does not (or is incomplete) is refetched.
- **F68-156** **Mirror, then Launchpad.**  `apt-get download <name>:<arch>=<version>` is tried
  first; if it yields no `.deb`, the package is fetched from Launchpad's permanent archive,
  `https://launchpad.net/ubuntu/+archive/primary/+files/<name>_<version>_<arch>.deb`, with the
  epoch (`N:`) stripped from the filename and the arch tried first, then `all`; transient errors
  retry, a 404 moves on.  The base is overridable with `AIML_LAUNCHPAD_BASE` (a local mirror, or a
  test server).  `KONTOR_TOKEN` is never sent to it.
- **F68-157** **Verification.**  The downloaded `.deb`'s sha256 is checked against the pin when
  one is given; a mismatch is an error and the cache entry is removed, so a bad download is never
  left behind or trusted.  `dpkg-deb` and `apt-get` are run with no shell (F68-53); a missing
  `dpkg-deb` is named.
- **F68-158** **The outcome.**  One line counts the pins by how they were had (mirror, launchpad,
  cached) and names the cache; each Launchpad fetch is also named.  The exit code is non-zero if
  any pin could not be had — neither in the mirror index nor on Launchpad, or a digest mismatch.

This is the capability of the former CI helper `tools/ci/fetch_pinned_debs.py`, moved into the
venv and (natively) into `exodus pkg install`; the CI script is retired once exodus ships it.

Tests: `tests/venv_deps/run.sh` fakes `apt-get`/`dpkg-deb` on PATH and points `AIML_LAUNCHPAD_BASE`
at a local server — mirror hit, cache hit, Launchpad fallback (epoch-stripped filename), and a
digest mismatch.

## 13. A compilation database — `aiml venv cdb` (decided 2026-12-07)

A clang compilation database (`compile_commands.json`) lets editors and tools — clangd above all —
understand a project's C/C++ the way its build does.  The compiler already knows every command, so
it writes the database from the same exodus project file `aiml build` reads (§7, F68-80); no second
source of truth, no Python.

- **F68-159** **What it does.**  `aiml venv cdb [--config <exodus.json>]… [-o <file>]` loads
  each config exactly as `aiml build` does and writes a `compile_commands.json`: an array of
  `{ directory, file, arguments, output }`, one entry per **C/C++** translation unit (`.c`, `.cc`,
  `.cpp`, `.cxx`).  `.aiml` sources and `.o` inputs are left out — the database is for the C/C++
  tooling that consumes it.  It does **not** build: nothing is compiled or linked.
- **F68-160** **The command is the build's.**  Each entry's `arguments` is the exact command the
  compiler would run for that unit (the same construction as the build, F68-86): the compiler, its
  flags, `-c <abs source> -o <object>`, the language standard, optimization, warnings, the search
  paths as `-I`, and the defines as `-D`.  `directory` is the working directory and `output` is the
  object the build would produce (`out/<name>/<source>.o`, F68-83), so the database and a real build
  never disagree.  `$AIML_VENV` resolves to `<dir>`.
- **F68-161** **Defaults.**  Without `--config`, the one config is `exodus.json`; `--config` repeats
  and several configs merge into one database.  Without `-o`/`--output`, the file is
  `compile_commands.json` in the working directory.  One line reports how many translation units
  were written.

Tests: `tests/build/run.sh` writes a project with a `.cpp`, a `.c` and an `.aiml` source and runs
`cdb` under a PATH that forbids exodus and Python — the database is valid JSON with an entry for
each C/C++ unit (the `.aiml` excluded), carrying the search path and defines, and nothing is built.

## 14. Workflows — packages, package types and venvs (overview)

This section draws together every package and venv use-case the sections above decide, so the whole
picture is in one place. Nothing here is new behaviour; it is a map of §§4–13.

### 14.1 A package becomes part of a build

`aiml build` (§7) and `aiml venv deps fetch` (§12) provision the three package types a
configuration can declare. Each type has its own path to the `$EXODUS_CACHE`; from there the build
links against it. There is one cache root (`__exodus_cache/`) with `apt/` (one payload per package),
`git/` (one build output per package) and `rpath/` (alias symlinks, below).

```mermaid
flowchart TD
  cfg["exodus.json — apt_packages, git_packages, conan_packages"] --> ty{"package type"}
  ty -->|"apt pin (name, arch, version, digest)"| A0
  ty -->|"git (url, ref, digest, setup_commands)"| G0
  ty -->|"conan"| C0

  subgraph APT["apt package — §7.2, F68-100"]
    A0{"in cache?<br/>payload + .deb, sha256 == digest"}
    A0 -->|yes| ADONE["use payload (F68-100a)"]
    A0 -->|no| A1["apt-get download — Ubuntu/apt.llvm.org mirror"]
    A1 -->|found| AV
    A1 -->|"missing (superseded)"| A2["Launchpad permanent archive<br/>Ubuntu packages only"]
    A2 -->|found| AV
    A2 -->|"missing (e.g. apt.llvm.org snapshot)"| A3["kontor generic store<br/>generic/apt/&lt;name&gt;/&lt;arch&gt;/&lt;sha256&gt;.deb — F68-100e"]
    A3 -->|found| AV
    A3 -->|missing| AFAIL["required → fail, naming every place tried;<br/>optional → skip (F68-100c)"]
    AV["verify sha256 == pin digest — F68-100b"] --> AX["dpkg-deb -x → payload/"]
    AX --> AR["payload lib dir joins the RUNPATH<br/>absolute; a ':' version → __exodus_cache/rpath/…%3a… alias — F68-102/102a"]
  end

  subgraph GIT["git package — §7.3"]
    G0{"in cache?<br/>__exodus_cache/git/&lt;name&gt;/current → digest"}
    G0 -->|yes| GDONE["use build output"]
    G0 -->|no| G1["clone + checkout ref/digest"]
    G1 --> G2["run setup_commands = build from source<br/>e.g. OpenSSL 3.5 ./Configure && make; emsdk install+activate"]
    G2 --> GC["cache at __exodus_cache/git/&lt;name&gt;/current"]
  end

  subgraph CON["conan package"]
    C0["declared by schema; none pinned today"]
  end

  ADONE --> LINK["link the target against the cache"]
  AR --> LINK
  GDONE --> LINK
  GC --> LINK
```

### 14.2 A venv is assembled and moved

`aiml venv create <dir>` (§2) turns a build tree — or an existing venv — into a self-contained venv, and
`aiml package` (§15) does the same for the release, from the pinned packages instead of `ldd`. The binary that carries the venv is scanned with
`ldd`; every shared object it needs that resolves **under the cache** is copied into `lib/` under the
name the loader asks for, and the RUNPATH is rewritten to `$ORIGIN/../lib`, so the venv no longer
depends on `$EXODUS_CACHE` existing (F68-58a). This is why the cache RUNPATHs of §14.1 must be
absolute: a relative entry would not resolve when `ldd` runs from elsewhere, and the library would be
silently dropped (F68-102a).

```mermaid
flowchart LR
  SRC["source of the aiml: a build tree (out/aiml + out/libaiml)<br/>or a venv (lib/libaiml.so) or --runtime &lt;libaiml.so&gt;"] --> CP["copy bin/aiml + lib/libaiml.so"]
  CP --> LDD["ldd the carried binaries"]
  LDD --> PICK{"each needed .so:<br/>resolves under $EXODUS_CACHE?"}
  PICK -->|yes| BUNDLE["copy into lib/&lt;soname&gt;"]
  PICK -->|"no (system lib, or already in a venv)"| SKIP["leave to the loader"]
  BUNDLE --> RP["RUNPATH → $ORIGIN/../lib"]
  SKIP --> RP
  RP --> META["write env, lib/aiml/aiml.packages.json, aiml.version (§1, §3, §4)"]
  META --> VENV["portable venv: bin/, lib/, env — its caches stay out of a layer (F68-2)"]
  VENV --> LAYER["publish as OCI layers / bundle in kontor — §11, §6.3"]
```

### 14.3 kontor and the self-hosting loop

kontor is the durable store that makes both §14.1's apt fallback and the self-build possible. A
masterv2 build **seeds** kontor with the pinned `.deb`s it provisioned (content-addressed by sha256)
and **publishes** the venv bundle it built; a later build (and every downstream project) **pulls** a
prebuilt aiml from kontor and builds the next one with it — no exodus, no Python in the build path.

```mermaid
flowchart TD
  subgraph CI["masterv2 build"]
    SEED["pull seed aiml from kontor<br/>generic/aiml/selfbuild-seed"] --> BUILD["aiml build ×N<br/>(provisions apt+git per §14.1)"]
    BUILD --> SDEB["seed each .deb → kontor<br/>generic/apt/…/&lt;sha256&gt;.deb — F68-100e"]
    BUILD --> PKG["aiml package (§15)"]
    PKG --> PUB["aiml package publish → kontor (§15)<br/>keys: &lt;sha&gt;, selfbuild-seed, v-tag, latest"]
  end
  PUB -. "becomes the seed for the next build" .-> SEED
  SDEB -. "durable deb source for §14.1 fallback" .-> BUILD
  PUB --> REL["v-tag → GitHub release asset"]
  PUB --> DOWN["downstream (cosmos, datacreatures): pull aiml,<br/>then aiml build their own .aiml — never compiles the compiler"]
```

### 14.4 The commands, by use-case

| Use-case | Command | Section |
| --- | --- | --- |
| Build a target (compiler, runtime, tool) from source | `aiml build -c <cfg>` | §7 |
| Provision only the pinned apt packages into the cache | `aiml venv deps fetch` | §12 |
| A clang compilation database for editors/clangd | `aiml venv cdb` | §13 |
| Create / refresh a portable venv from a build or venv | `aiml venv create <dir> [--runtime …]` | §2, §14.2 |
| Every other subcommand: on the active venv (`. <venv>/env`) | `aiml venv <verb> …` | F68-3 |
| Install a built tool into a venv (from git or kontor) | `aiml venv install <name> <source>` | §6 |
| Add an asset package to a venv | `aiml venv asset …` | §9 |
| Publish a tool's sources, or the whole venv as an image | `aiml venv publish [--oci]` | §6.3, §11 |
| Pack a built project as one tar.gz | `aiml package` | §15 |
| Put such a package into kontor | `aiml package publish <file>` | §15 |
| Set up the services a tool declares | `aiml venv service install <name>` | §16 |
| A shell with the venv in it | `aiml venv activate` | §3.2 |
| Update a venv's aiml: GitHub, kontor, a file | `aiml venv update [--kontor … \| --path …]` | §10 |

## 15. A project as a package — `aiml package` (decided 2026-12-19)

```
aiml package [--version <v>] [-o <file.tar.gz>]
aiml package publish <file.tar.gz> [--kontor <url>] [--tag <t>]… [--overwrite]
```

What `aiml venv install` places into a venv, as one archive instead: to hand on, to update a venv
from (F68-174), to publish.  aiml's own release is made this way, without a script;
`tools/ci/check_package.aiml` proves the result.

- **F68-170** **It packs what is built.**  In the project's directory, from the same
  `aiml.tool.json` as `install` (F68-54), with the same rules for `files` (F68-54a): `programs` to
  `bin/`, `libraries` to `lib/`, `package` to `lib/aiml/<name>/`, `files` where they say, and the
  version in `lib/<name>.version`.  All of it lies in one directory
  `<name>-<version>-linux-<arch>/`.  Nothing is built and nothing is sent; a file that is not there
  ends it with its name.  Here two files with one target are an error — in a package there is
  nobody else's file that could stay.  The version is `--version`, else the manifest's; the
  archive goes to `out/dist/<name>-<version>-linux-<arch>.tar.gz` or `-o`, with its `.sha256`
  next to it, and is reproducible as in F68-151.
- **F68-171** **The libraries it needs come along.**  Every shared library that a program or
  library needs — directly or through another — and that comes from an apt package pinned in one
  of the `configs` (§7.2) is copied into `lib/`.  What is not pinned belongs to the target system,
  and so do, pinned or not: glibc and its loader, the OpenGL/driver stack (libGL, libEGL, libdrm,
  libgbm, libvulkan, libgallium …), libudev, libsystemd, and libstdc++ and libgcc_s, which the
  host's libGL loads too.
- **F68-172** **And they are found.**  The search path of every program in the package becomes
  `$ORIGIN/../lib`, of every library `$ORIGIN`, as `DT_RPATH`: unlike `DT_RUNPATH` it also holds
  for what a bundled library loads in turn.  The paths of the build machine disappear.  aiml does
  it in place, without `patchelf`, which is why a binary needs a search path to begin with: one
  that has none, or a shorter one, is refused with the linker flag to add; so is one that loads a
  library by a path (a library linked without a soname).  The build outputs are not touched.
- **F68-173** **Licences.**  A build configuration names its licence file with `license_file`
  (relative to the project).  The package holds the licence files of all `configs` at the top.  One
  file named by several configurations is there once; two different files of the same name are an
  error, and so is a missing one.
- **F68-175** **Publishing is a second step with a file in hand.**  `aiml package publish <file>`
  sends a package to kontor: as an OCI image `<name>:<tag>` in two layers (§11) and, for the
  consumers that still read it, as `generic/<name>/<tag>/<name>-<arch>-linux.tar.gz`, both without
  the top directory; aiml's gets the marker `env` of F68-20, since it is a venv.  Name and version
  are the package's own; a file `aiml package` did not make is refused.  The tag is the version;
  `--tag` (repeatable) replaces that, e.g. with a commit and `latest`.  A version kontor has
  already is refused, `--overwrite` sends it anyway; any other tag is a pointer and moves.  Address
  and token as everywhere: `kontor.env` (§3.1), else `--kontor` and `$KONTOR_TOKEN`.

Tests: `tests/package/run.sh` — a project with a program, a library, and two pinned libraries of
which only one is needed directly: the list of files, the search paths, the program run from the
unpacked package with the build tree and the cache moved away, the same bytes twice, every refusal
above; publishing against `tests/package/kontor_stub.aiml`, a generic store and a registry that want
a token.

## 16. Services — `aiml venv service` (decided 2026-12-19)

```
aiml venv service install <name> [--user] [--lan]
aiml venv service remove <name> [--user]
aiml venv service show <name> [--user] [--lan]
aiml venv service list
```

A tool that runs as a service used to bring a script of its own that wrote systemd units, each
project another.  Now it **declares** them, and the venv it is installed in sets them up.

- **F68-190** **The declaration is systemd's.**  `service` in `aiml.tool.json`: a name per service,
  and for each the sections and keys of a unit file, unchanged; a list is the key repeated.

  ```json
  "service": {
    "server": {
      "Unit":    { "After": "network.target" },
      "Service": {
        "ExecStart": "$AIML_VENV/bin/demo-server",
        "Environment": ["DB=$AIML_VENV/../data"],
        "ReadWritePaths": "$AIML_VENV/../data",
        "Restart": "on-failure"
      },
      "lan": { "Service": { "Environment": "BIND=0.0.0.0" } }
    }
  }
  ```

  aiml knows no list of systemd's keys: what one means is in systemd's manual, whether it is right
  systemd says (F68-195).  Checked is only the form: the sections `Unit`, `Service`, `Install` and
  `lan`, an `ExecStart`, one line per value.  `install` keeps the declaration in the venv
  (`lib/aiml/aiml.services/<name>.json`), so setting up needs no repository; `remove` takes it
  along.  The unit of service `server` of tool `demo` is `demo-server.service`.
- **F68-191** **`AIML_VENV` is in every unit**, with the venv the tool is installed in — also where
  the declaration says something else.  The assets of F68-188 depend on it.
- **F68-192** **`$AIML_VENV` in a value** (also `${AIML_VENV}`) becomes the venv's path, together
  with the path behind it and without `..`: systemd takes only such paths.  Data belongs next to
  the venv, not into it — `$AIML_VENV/../data` — because `update`, `ufo venv deploy` and a new venv
  must not touch it.  Nothing else is replaced; `%h` and `$MAINPID` are systemd's.
- **F68-193** **Defaults**, each only where the declaration says nothing: `Description`,
  `WantedBy=multi-user.target` (`--user`: `default.target`) when there is no `Install`; for a
  system service `User=` the calling user — a service as root must be asked for — and
  `IPAddressDeny=any` with `IPAddressAllow=localhost`: a service that was just set up is reachable
  from this machine alone.
- **F68-194** **`--lan`** opens it: the address restriction of F68-193 is not set, and the sections
  under `lan` are laid over the others — a key replaces the key, an `Environment` variable the
  variable of that name.  `--user` sets the services up for the calling user, without `sudo`;
  systemd cannot restrict addresses there, so the program's own address decides.
- **F68-195** **Setting up.**  The units are written to a scratch directory and shown to
  `systemd-analyze verify`; what it refuses changes nothing.  Directories in `ReadWritePaths` next
  to the venv are made.  Then the units go to `/etc/systemd/system` (through `sudo` when the
  caller is not root; `--user`: `~/.config/systemd/user`), are enabled and started, and units of
  this tool that it no longer declares are stopped and removed.  The first line of a unit says that
  aiml wrote it and for which venv: a unit of the same name that somebody else wrote, or that
  belongs to another venv that still exists, is refused.  `aiml venv install` never sets up a
  service by itself; it names the command.

Tests: `tests/package/run.sh` — the units `show` prints, `install` and `remove` into a directory of
their own with stand-ins for `sudo` and `systemctl`, and every refusal.

## 17. A venv that is being changed cannot be used (decided 2026-12-27)

Several projects, tests and people share one venv.  A compile that starts while `update` replaces
the compiler, the runtime and the libraries one after the other gets some of each.

- **F68-200** **Who uses it.**  An aiml that lies in a venv holds a shared lock on it from its start
  to its end; so does an aiml from elsewhere on the venv `$AIML_VENV` names.  While somebody changes
  the venv, it says so, with the command and the process, waits, and goes on when the change is done
  — as the new `bin/aiml`, started again with the same arguments.  The locks are `flock(2)` on two
  files, `<venv>/.lock/change` and `<venv>/.lock/use`: the kernel drops them with the process, so a
  change that is killed or crashes never leaves the venv locked.  `.lock/` is not part of a layer
  (§11), and no tool may place files there (F68-54a).  A venv whose `.lock/` can be neither read nor
  made (somebody else's, read-only) is used without a lock.
- **F68-201** **Who changes it.**  `create` on a venv that is there, `install`, `remove`, `update`,
  `asset install` and `asset remove` have the venv to themselves while they place or remove files —
  not while they download, check or build.  They first let nobody new in, then wait for those who
  use the venv, and name them.
- **F68-202** **Nobody waits for himself.**  What the change starts passes, and so does an aiml
  started by one that already uses the venv: the change waits for that one, which has to be able to
  end.  An aiml program that runs `aiml venv install` is not waited for by it.
- **F68-203** **Not for ever.**  After 15 minutes (`$AIML_VENV_WAIT`, in seconds; 0: at once) a
  change gives up with exit 1, names who uses the venv, and has changed nothing.

The tools in `bin/` other than aiml take no lock: a running one keeps the files it has opened
(F68-12), and a service must not stop starting because of an update.

Tests: `tests/venv/run.sh` §17.
