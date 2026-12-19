// build.h — `aiml build` (spec/68 §7): an aiml project built from its exodus
// project file by the compiler itself — compile, link, hooks run by the JIT.
// No exodus and no Python: what a venv needs to build a tool is itself and a
// linker.
#pragma once
#include <stdint.h>

#include <string>
#include <vector>

#include <yaml-cpp/yaml.h>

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

// The regular files below `root` that match `pattern` (relative, `**` as in `sources`), as
// paths starting with `root`, sorted.
std::vector<std::string> globFiles(const std::string& root, const std::string& pattern);

// What `aiml package` needs from a project file (spec/68 §15): the licence file it names, "" for
// none, and the unpacked directories of its pinned apt packages, whether they are there or not.
// false with `err` set when the file cannot be read.
bool packageInputs(const std::string& config, std::string& licenseFile, std::vector<std::string>& payloads,
                   std::string& err);

// A YAML node as JSON text.
std::string jsonText(const YAML::Node& node);

}  // namespace build
}  // namespace aiml
