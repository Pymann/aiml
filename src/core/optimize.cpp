// spec/70 §12 — see optimize.h for the contract.
#include "optimize.h"

#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Target/TargetMachine.h>

namespace aiml {

int32_t optimizeLevelFromArg(const std::string& arg) {
    int32_t level = -1;
    if (arg.size() == 3 && arg.compare(0, 2, "-O") == 0 && arg[2] >= '0' && arg[2] <= '3') {
        level = arg[2] - '0';
    }
    return level;
}

llvm::CodeGenOptLevel codeGenLevel(int32_t level) {
    llvm::CodeGenOptLevel cg = llvm::CodeGenOptLevel::Default;
    if (level == 1) { cg = llvm::CodeGenOptLevel::Less; }
    if (level == 3) { cg = llvm::CodeGenOptLevel::Aggressive; }
    return cg;
}

void optimizeModule(llvm::Module& M, llvm::TargetMachine* tm, int32_t level) {
    if (level > 0) {
        llvm::OptimizationLevel ol = llvm::OptimizationLevel::O2;
        if (level == 1) { ol = llvm::OptimizationLevel::O1; }
        if (level == 3) { ol = llvm::OptimizationLevel::O3; }

        // Declared in this order so that they are destroyed in the reverse one:
        // the managers hold references to each other.
        llvm::LoopAnalysisManager lam;
        llvm::FunctionAnalysisManager fam;
        llvm::CGSCCAnalysisManager cgam;
        llvm::ModuleAnalysisManager mam;
        llvm::PassBuilder pb(tm);
        pb.registerModuleAnalyses(mam);
        pb.registerCGSCCAnalyses(cgam);
        pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam);
        pb.crossRegisterProxies(lam, fam, cgam, mam);
        static_cast<void>(pb.buildPerModuleDefaultPipeline(ol).run(M, mam));
    }
}

}  // namespace aiml
