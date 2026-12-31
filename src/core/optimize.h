// spec/70 §12 — `-O<n>`: LLVM's standard per-module pipeline over the finished
// module, before code generation.  Without the option (level 0) nothing here
// runs and the object is the one aiml has always written.
#pragma once
#include <cstdint>
#include <string>

#include <llvm/Support/CodeGen.h>

namespace llvm { class Module; class TargetMachine; }

namespace aiml {

// "-O0" … "-O3" → 0…3; anything else (also "-O", "-Os") → -1.
int32_t optimizeLevelFromArg(const std::string& arg);

// The effort of the code generator that goes with a level.  Level 0 keeps LLVM's
// default, which is what aiml uses without the option.
llvm::CodeGenOptLevel codeGenLevel(int32_t level);

// Runs the O<level> pipeline on a verified module.  No-op at level 0.  tm supplies
// the target's cost model and must fit the module's triple and data layout.
void optimizeModule(llvm::Module& M, llvm::TargetMachine* tm, int32_t level);

}  // namespace aiml
