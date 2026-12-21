// build_units.h — `aiml build` compiles an aiml program unit by unit (spec/68 F68-196).
//
// The entry source is compiled with `--import-list`: its own object, and the list of every
// module it imports (transitively).  Each of those is then compiled as a unit of its own
// (`--unit`), `jobs` at a time, each in its own process; a unit whose object is newer than
// everything its `.d` names, built with the same command, is not compiled again.  At the end
// one `--build-facts` run checks the whole build (dead prefabs, services, enums) over the
// facts every unit wrote.
#pragma once
#include <stdint.h>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace aiml {
namespace build {

struct UnitPlan {
    std::string compiler;                // the aiml compiler that compiles the units
    std::vector<std::string> flags;      // after `-o OBJECT`: asset roots, includes, defines
    std::vector<std::string> entryFlags; // for the entries only (wasm: --target wasm32 --emit-main)
    std::vector<std::string> unitFlags;  // for the units only (wasm: --target wasm32)
    std::vector<std::string> env;
    std::vector<std::string> stamps;     // files newer than an object make it out of date
    std::filesystem::path dir;           // the objects' directory
    std::string objExt;                  // ".o", or ".ll" for wasm
    int32_t jobs = 0;                    // <= 0: one per processor
};

// Runs `cmd` with `env` added, its stdout and stderr into `out`; returns the exit code
// (127: it could not be run).
using RunCapture = std::function<int32_t(const std::vector<std::string>& cmd,
                                         const std::vector<std::string>& env, std::string& out)>;

// Compiles `entries` (paths of .aiml sources) and every module they import into plan.dir.
// `objectOf` names an entry's object.  On success `objects` holds every object to link,
// sorted; objects of modules no entry imports any more are removed from plan.dir.  false:
// `err` names the first failure (the compiles running then finish first).
bool compileUnits(const UnitPlan& plan, const std::vector<std::string>& entries,
                  const std::function<std::filesystem::path(const std::string&)>& objectOf,
                  const RunCapture& run, const std::function<void(const std::string&)>& say,
                  std::vector<std::string>& objects, std::string& err);

// The object a unit (an imported module, spelled as the entry's import list spells it)
// compiles to: DIR/PATH-with-every-non-alphanumeric-character-as-_ plus EXT, the name the
// single-process compile gives an import's side object.
std::filesystem::path unitObject(const std::filesystem::path& dir, const std::string& unit,
                                 const std::string& ext);

}  // namespace build
}  // namespace aiml
