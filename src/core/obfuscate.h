// spec/73 — code obfuscation.  Opaque-branch pass (§2), the free-on-the-live-path
// core: a function marked `decorator: [obfuscate]` gets conditional branches whose
// predicate is a provable identity (always false) built from a value the backend
// cannot fold through, guarding a cold decoy block laid out off the hot path.
//
// Correctness is the whole game: the predicate is false for EVERY program state
// (F73-13), so the decoy never runs and observable behaviour is unchanged
// (F73-18).  This header exposes a single entry point; the logic lives in
// obfuscate.cpp so the heavy LLVM headers stay out of the compiler core.
#pragma once
#include <cstdint>

namespace llvm { class Function; class Module; class LLVMContext; }

namespace aiml {

// Transform F in place.  No-op unless level >= 2 and F is a definition.
// density: 1 = low, 2 = medium, 3 = high (F73-17).  seed drives all random
// choices so a build is reproducible and two seeds diverge (F73-4, F73-16).
void obfuscateFunction(llvm::Function& F, llvm::Module& M, llvm::LLVMContext& C,
                       uint64_t seed, int32_t level, int32_t density);

} // namespace aiml
