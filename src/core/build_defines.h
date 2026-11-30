// build_defines.h — spec/72: build constants.
//
// A define is a constant global that the build configuration (or `--define` on the
// command line) puts into every file of the compilation that names it.  `when:` picks
// top-level declarations by such constants, and an `if:` whose condition consists of them
// is decided while compiling.
#pragma once

#include <string>

namespace AIML { namespace AST { class Program; } }

namespace aiml {

// F72-1/F72-2: `<name>=<JSON value>`.  false + `err` = refused (name rules, null, syntax).
bool definesAdd(const std::string& spec, std::string& err);

// The defines as one canonical line, for the object cache (F72-9).  "" = none.
std::string definesKey();

// F72-8: the names of the defines that `text` mentions are "read".
void definesNoteReader(const std::string& text);
// F72-8: warn once per define no file of this compilation named.
void definesReportUnread();

// F72-3/4/11..13: the file's text with the defines applied and every top-level `when:`
// resolved.  Line numbers are kept: a chosen item stays on its lines, everything else
// becomes blank lines.  true = `out` holds the text to compile (changed or not);
// false = an error was logged (`where` names the file).
bool applyBuildConstants(const std::string& text, const std::string& where, std::string& out,
                         bool& changed);

// F72-10: an `if:` whose condition is made of literals and the file's `const` globals with a
// literal value keeps only the branch it takes.
void foldConstantIfs(AIML::AST::Program* prog);

}  // namespace aiml
