// spec/74 — validate a function's `uses_assets` decorators at compile time.
#pragma once

namespace AIML { namespace AST {
struct FunctionDecl;

// Emits LOG_ERROR for a path that is not under an asset root / does not exist, a
// folder with no asset of the declared kind, or a manifest stem with no matching
// asset (spec/74 F74-10) -- each a build-stopping error, all reported.  No-op when
// the function declares no uses_assets.
void checkUsesAssets(const FunctionDecl& func);

} } // namespace AIML::AST
