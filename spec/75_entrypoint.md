# venv entrypoint — a launch script built, run and published with the tool (draft 2026-11-30)

Status: **draft**, not yet decided.  Partially implemented: §1 (the `entrypoint` config field)
and §2/§2 running — `aiml build --run` runs it after a successful build under the venv env,
forwards `-- args`, and propagates its exit code (F75-1..5) — are in.  §3 (the fixed installed
location, the install-record marker and the consumer-side `aiml venv <dir> run`, F75-6/7) is not
yet built; a path-form entrypoint already travels with the tool publish (F75-6), so the remaining
work is where it lands and how the consumer launches it.

The case: a built aiml tool is rarely one bare binary a user runs by hand.  It is started a
particular way — environment set, flags passed, a server brought up, a data dir prepared first.
Today that lives in a per-repository script (`scripts/run.sh`, a README line), outside everything
`aiml build` / `aiml venv` knows about: it is not run after a build, and it is not in what
`aiml venv <dir> publish` sends to kontor, so whoever pulls the runnable program still has to be told
how to start it.  spec/68 §6.3/§11 made publishing scriptless; the launch step is the piece still
left in a side script.

This feature gives a venv configuration an **entrypoint**: a shell script that `aiml` runs after a
successful build, and that travels inside the published bundle so the program arrives runnable.

## 1. The field

- **F75-1** **`entrypoint` in the build configuration.**  A key alongside the other spec/68 §7
  configuration fields (F68-81).  Its value is a POSIX `sh` script: either a path to a file in the
  project (preferred — it is a tracked file like any source), or an inline string for a one-liner.
  *(Open question: allow both forms, or a path only?  A path is a real file that `git ls-files` and
  the asset/source machinery already see; an inline string is handy but hides the script from
  tooling.  Draft: accept both, path recommended.)*
- **F75-2** **It is `sh`, run with the venv active.**  The script runs under `. <venv>/env`
  (spec/68 §3): `$AIML`, `$AIML_VENV` and `PATH` are set, the runtime's RUNPATH resolves, so the
  script can start the built binary (and call `aiml`) without knowing absolute paths.  Its working
  directory and argument forwarding are §2.

## 2. Running after a build

- **F75-3** **`aiml build` runs the entrypoint after a successful build, on request.**  After the
  link succeeds (spec/68 §7, the `pre_linkage`/post-link hooks), `aiml build -c <config>` runs the
  configuration's entrypoint when asked to — `aiml build -c <config> --run` (name to settle).  A
  build with no entrypoint and `--run` is an error naming the configuration; a build that only
  builds is unchanged.  *(Open question: is running opt-in via `--run`, or does an entrypoint run by
  default after its build?  Draft: opt-in — a build step should not start a server unless asked.)*
- **F75-4** **Arguments reach the script.**  Everything after `--` on the `aiml build` line is
  forwarded to the entrypoint as its `$@`, so `aiml build -c app.json --run -- --port 8080` starts
  the tool with `--port 8080`.  The script's exit code is the command's exit code.
- **F75-5** **Where it runs.**  The working directory is the project root (the configuration's
  location), and `$AIML_VENV` points at the venv used for the build, so the script finds both the
  sources it shipped beside and the binary it just built.  *(Open question: run from the project
  root, or from the build output directory?  Draft: project root, with the output dir in an env
  var.)*

## 3. Published with the tool

- **F75-6** **It already travels with a tool publish — the spec only fixes where it lands.**
  `aiml venv <dir> publish` (spec/68 §6.3) sends the configuration to kontor **twice**: the manifest
  on its own (`PUT /exodus/<name>/<version>/exodus.json`, F68-71) and inside the package, which is
  `git ls-files` of the repository (F68-72).  So the `entrypoint` field — it lives in the build
  configuration — and a path-form entrypoint script (a tracked file) are *already* in kontor; this
  feature adds no upload step.  What the spec fixes is the **installed layout**: on install (§6.1)
  the tool's package unpacks under `lib/aiml/<name>/`, so the entrypoint is found at its configured
  path there, and the install record (F68-56) notes the configuration has one.  A project with no
  `exodus.json` (cosmos: many config files, `aiml.tool.json` as the manifest, F68-71) keeps the
  `entrypoint` in whichever build-config file it builds from; that file is tracked too, so it is in
  the package the same way.
- **F75-6a** **Not the §11 release bundle.**  The OCI/venv release of spec/68 §11 is the compiler,
  runtime and libraries — no project, no `exodus.json`, no entrypoint.  The entrypoint belongs to a
  published *tool/program* (§6.3), not to the compiler release; §11 is untouched by this feature.
- **F75-7** **A pulled tool is runnable.**  After `aiml venv <dir> install <name> --kontor …`
  (spec/68 §6.1) brings the program down and builds it, the consumer starts it the same way the
  author did —
  `aiml venv <dir> run` (name to settle) activates `env` and runs the packed entrypoint with any
  forwarded arguments.  This is the point of the feature: the way to start the tool travels with the
  tool, instead of living in a repository the consumer may not have.
- **F75-8** **One entrypoint per configuration.**  A configuration has at most one; variants
  (spec/68 §7.6 `extends`) may each set their own, merged like any other scalar field, so a `server`
  and a `cli` configuration of one project publish different launchers.

## 4. What it is not

- **F75-9** **Not a build step.**  The entrypoint runs *after* the build and does not take part in
  it; it cannot change what is compiled.  `pre_compilation` / `pre_linkage` (spec/68 §7) remain the
  hooks that run *during* a build.
- **F75-10** **Not a sandbox.**  It is a shell script with the user's privileges — the same trust as
  the repository's own `run.sh` it replaces.  Pulling a tool from kontor and running its entrypoint
  runs that author's script; this is no more and no less than installing any tool.  A consumer who
  wants to inspect first reads the packed `entrypoint` before `run`.

## 5. Open questions (to settle before "decided")

- `--run` opt-in vs. run-by-default after a build (F75-3).
- The consumer-side verb: `aiml venv <dir> run`, or fold it into an existing subcommand (F75-7).
- Inline string vs. path-only for the field (F75-1).
- Working directory on run (F75-5).
- Does `publish` refuse a path-form entrypoint that `git` does not track, the way it refuses an
  untracked manifest (F68-72)?

## 6. Tests (to write before the implementation)

`aiml build --run` runs the entrypoint after a successful build and forwards `-- …` arguments and
the exit code (F75-3/4); `--run` with no entrypoint configured is a named error; a build without
`--run` never runs it (F75-3); `publish` places the script at the fixed bundle location and records
it, and an installed/pulled venv runs it with `aiml venv <dir> run` (F75-6/7); two `extends` variants
publish their own entrypoints (F75-8); and an entrypoint's non-zero exit becomes the command's exit
code (F75-4).
