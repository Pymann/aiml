// venv.h — aiml environments (spec/68).
//
//   <venv>/bin/aiml  lib/libaiml.so  lib/aiml/aiml.packages.json  env
//
// `aiml venv create <dir>` creates or updates one; the compiler reads the
// package table of the venv it belongs to as the last choice (spec/68 F68-30).
// Every other subcommand works on the ACTIVE venv ($AIML_VENV, else the venv
// this aiml lies in, F68-3):
//
// `aiml venv install <name> (--git <url> [--ref <r>] | --path <dir>
//                                  | --kontor <url> [--version <v>])`
// fetches a tool, builds it WITH THIS VENV and places its results (§6);
// `install --all --kontor <url>` takes every tool that kontor holds (§6.1).
// `publish [<name>] [--path <dir>] --kontor <url>` puts a tool's sources into
// kontor, where `install --kontor` finds them (§6.3).
// `list` and `remove` work off the record the install leaves behind.
// `asset install|publish|list|remove` handles asset packages: blobs in kontor's
// generic store, placed under <venv>/assets/<name>/ (§9).
// `activate` starts a shell in the venv (§3.2), `service` sets up the systemd services a tool
// declares (§16).
#pragma once
#include <stdint.h>
#include <string>
#include <vector>

namespace aiml {
namespace venv {

// The venv that contains this compiler image (aiml binary or libaiml.so),
// "" when it is in none (F68-31).
std::string ownRoot();

// F68-2: the two caches.  An aiml that lies in a venv keeps them in that venv,
// and only there: <venv>/__aiml_cache and <venv>/__exodus_cache ($AIML_CACHE
// and $EXODUS_CACHE do not move them).  Outside a venv: $AIML_CACHE, else
// __aiml_cache (relative, i.e. in the working directory); $EXODUS_CACHE, else
// $AIML_VENV/__exodus_cache when a venv is active, else __exodus_cache.
std::string aimlCacheDir();
std::string exodusCacheDir();

// spec/68 F68-185: an aiml that lies in a venv sets AIML_VENV, AIML and PATH for itself and
// everything it starts.  Called once, at the start of main().
void enterOwnVenv();

// The project of the working directory: `name` of aiml.tool.json, else of
// exodus.json, else "" (spec/68 F68-121).
std::string projectName();

// <venvRoot>/assets/<project> when that directory exists, else "" — the one asset
// package a compile of that venv's compiler sees (spec/68 F68-121).
std::string projectAssetRoot(const std::string& venvRoot);

// projectAssetRoot of the venv this compiler lies in: what every compile adds to
// its --asset-roots.  Says once when there are packages but no project name.
std::string ownAssetRoot();

// `aiml venv create <dir> [--runtime <libaiml.so>]`, `aiml venv <verb> ...` —
// args after "venv".  Prints
// what it did or why not; returns the process exit code.
int32_t command(int32_t argc, char** argv);

// `aiml package …` (spec/68 §15) — args after "package"; returns the exit code.
int32_t packageCommand(int32_t argc, char** argv);

// Run a program without a shell (argv as given), in `cwd` when not empty,
// with `env` ("K=V") added to this process's environment.  `out` captures
// stdout when given.  Returns the exit code, 127 when it could not be started.
// Shared with `aiml build` (spec/68 §7, F68-86).
int32_t runProgram(const std::vector<std::string>& args, const std::string& cwd,
               const std::vector<std::string>& env, std::string* out);

// GET `url` (redirects, proxy from the environment, TLS) into `toFile`; false with
// `err` set unless the answer was 200.  Shared with `aiml build`'s apt fetch
// (spec/68 F68-100a).  $KONTOR_TOKEN goes along only with `kontorAuth` — a URL
// the caller knows to be kontor's (F68-63, F68-100e); never to a mirror or Launchpad.
bool download(const std::string& url, const std::string& toFile, std::string& err, bool kontorAuth = false);

// The sha256 of a file as 64 hex digits, "" when it cannot be read.
std::string sha256File(const std::string& path);

}  // namespace venv
}  // namespace aiml
