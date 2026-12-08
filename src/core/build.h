// build.h — `aiml build` (spec/68 §7): an aiml project built from its exodus
// project file by the compiler itself — compile, link, hooks run by the JIT.
// No exodus and no Python: what a venv needs to build a tool is itself and a
// linker.
#pragma once
#include <stdint.h>

#include <string>
#include <vector>

namespace aiml {
namespace build {

// `aiml build [-c <config.json>]… [--all] [--strip]` — args after "build".  Prints each
// command before it runs; returns the process exit code.
int32_t command(int32_t argc, char** argv);

// spec/68 §13: write a clang compilation database (compile_commands.json) for the C/C++
// translation units of the given exodus project configs to outPath — the exact command
// `aiml build` would compile each with, so clangd and friends understand the project.
// No build.  Returns 0 on success, non-zero (with a message on stderr) on error.
int32_t compileCommands(const std::vector<std::string>& configs, const std::string& outPath);

}  // namespace build
}  // namespace aiml
