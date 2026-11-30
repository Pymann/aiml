// spec/73 §2 — opaque-branch obfuscation.  See obfuscate.h for the contract.
#include "obfuscate.h"

#include <llvm/IR/Function.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

#include <vector>
#include <string>
#include <random>
#include <functional>

namespace aiml {

// A module-level i64 the compiler cannot fold through.  Every predicate we
// build is a provable identity (always false) regardless of what it holds, so
// its value never affects behaviour; it exists only to deny the back end a
// constant.  Loaded `volatile`, so instruction selection keeps it unknown and
// cannot prune the branch (F73-12).  Internal, with no fresh external symbol
// (F73-15b).
static llvm::GlobalVariable* opaqueState(llvm::Module& M, llvm::LLVMContext& C, uint64_t seed) {
    const char* name = "__aiml_obf_state";
    if (auto* g = M.getNamedGlobal(name)) return g;
    auto* i64 = llvm::Type::getInt64Ty(C);
    return new llvm::GlobalVariable(
        M, i64, /*isConstant=*/false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantInt::get(i64, seed ? seed : 0x9E3779B97F4A7C15ULL), name);
}

// p = ((x * (x+1)) & 1) == 1.  x*(x+1) is the product of two consecutive
// integers, hence even, so the low bit is 0 and p is false for every x.  The
// correlation between x and x+1 is exactly what an independent known-bits pass
// cannot see, so the branch is never folded away (F73-13).  x is a value the
// block already has in hand once loaded; no further load is added (F73-12).
static llvm::Value* opaquePredicate(llvm::IRBuilder<>& b, llvm::Value* x,
                                    llvm::Value*& prodOut) {
    auto* i64 = x->getType();
    llvm::Value* xp1  = b.CreateAdd(x, llvm::ConstantInt::get(i64, 1), "obf.xp1");
    llvm::Value* prod = b.CreateMul(x, xp1, "obf.prod");
    prodOut = prod;
    llvm::Value* lob  = b.CreateAnd(prod, llvm::ConstantInt::get(i64, 1), "obf.lob");
    return b.CreateICmpEQ(lob, llvm::ConstantInt::get(i64, 1), "obf.p");
}

void obfuscateFunction(llvm::Function& F, llvm::Module& M, llvm::LLVMContext& C,
                       uint64_t seed, int level, int density) {
    if (level < 2 || F.isDeclaration()) return;

    std::mt19937_64 rng(seed ^ std::hash<std::string>{}(F.getName().str()));
    auto* i64 = llvm::Type::getInt64Ty(C);
    llvm::GlobalVariable* g = opaqueState(M, C, seed);

    // Snapshot eligible blocks: only plain branch/return terminators, no EH
    // pads (F73-18 — never touch unwinding).
    std::vector<llvm::BasicBlock*> blocks;
    for (auto& BB : F) {
        llvm::Instruction* term = BB.getTerminator();
        if (!term) continue;
        if (!llvm::isa<llvm::BranchInst>(term) && !llvm::isa<llvm::ReturnInst>(term)) continue;
        if (BB.isLandingPad()) continue;
        bool pad = false;
        for (auto& I : BB) if (I.isEHPad()) { pad = true; break; }
        if (pad) continue;
        blocks.push_back(&BB);
    }
    if (blocks.empty()) return;

    int stride   = (density <= 1) ? 2 : 1;   // low: every other block
    int perBlock = (density >= 3) ? 2 : 1;   // high: twice per block
    // Size budget (F73-17): cap total insertions relative to the block count.
    size_t cap = blocks.size() * 2 + 4;
    size_t inserted = 0;

    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        if (stride == 2 && (bi % 2)) continue;
        llvm::BasicBlock* BB = blocks[bi];
        for (int k = 0; k < perBlock && inserted < cap; ++k) {
            llvm::Instruction* term = BB->getTerminator();
            // Split before the terminator: BB | cont{terminator}.  splitBasicBlock
            // rewires successor PHIs to cont for us.
            llvm::BasicBlock* cont = BB->splitBasicBlock(term, "obf.cont");
            llvm::Instruction* uncond = BB->getTerminator();  // the fresh `br cont`

            llvm::IRBuilder<> b(uncond);
            llvm::LoadInst* x = b.CreateLoad(i64, g, "obf.x");
            x->setVolatile(true);
            llvm::Value* prod = nullptr;
            llvm::Value* pred = opaquePredicate(b, x, prod);   // always false

            // Cold decoy — looks like real work, touches nothing observable
            // (F73-15a): arithmetic over the live value, left in a volatile
            // store to our own scaffold global so the back end keeps it.
            llvm::BasicBlock* cold = llvm::BasicBlock::Create(C, "obf.cold", &F, cont);
            {
                llvm::IRBuilder<> cb(cold);
                llvm::Value* d = cb.CreateXor(prod, llvm::ConstantInt::get(i64, (uint64_t)rng()), "obf.d");
                d = cb.CreateMul(d, llvm::ConstantInt::get(i64, ((uint64_t)rng() | 1)), "obf.d2");
                cb.CreateStore(d, g)->setVolatile(true);
                cb.CreateBr(cont);
            }

            // Replace `br cont` with `br p, cold, cont`, weighted so cold is
            // unlikely → the back end lays it out of line, off the hot path
            // (F73-11).
            llvm::MDBuilder mdb(C);
            auto* condbr = llvm::BranchInst::Create(cold, cont, pred);
            llvm::ReplaceInstWithInst(uncond, condbr);
            condbr->setMetadata(llvm::LLVMContext::MD_prof,
                                mdb.createBranchWeights(1, 1u << 20));

            ++inserted;
            BB = cont;   // chain further insertions down the tail
        }
    }
}

} // namespace aiml
