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
#include <algorithm>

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

// spec/73 §2, stage 2 (MBA).  The stage-1 predicate ((x*(x+1))&1)==1 is a *known*
// identity an SMT solver proves UNSAT in one step, so a symbolic deobfuscator prunes
// the branch at only a constant cost (see the decompile-cost measurement).  To make
// that attacker work harder the predicate is now a mixed boolean-arithmetic (MBA)
// tangle that evaluates to zero for every input but that naive simplifiers cannot
// reduce and a solver must grind through.
//
// Foundation identity, exact for any fixed-width bitvectors a, b:
//     a + b  ==  (a ^ b) + ((a & b) << 1)
// so  z0 = (a + b) - ((a ^ b) + ((a & b) << 1))  is always 0.  Each extra depth
// level folds in another copy of the identity over the running (non-constant) z and
// a fresh constant, keeping the value 0 while growing the expression.  Inputs derive
// from the volatile x (F73-12), so nothing folds to a constant 0 at compile time.
static llvm::Value* mbaZero(llvm::IRBuilder<>& b, llvm::Value* a, llvm::Value* bb,
                            int depth, std::mt19937_64& rng) {
    auto* i64 = a->getType();
    auto one  = llvm::ConstantInt::get(i64, 1);
    auto id0 = [&](llvm::Value* x, llvm::Value* y) -> llvm::Value* {   // == 0
        llvm::Value* s  = b.CreateAdd(x, y);
        llvm::Value* xr = b.CreateXor(x, y);
        llvm::Value* an = b.CreateShl(b.CreateAnd(x, y), one);
        return b.CreateSub(s, b.CreateAdd(xr, an));
    };
    llvm::Value* z = id0(a, bb);
    if (depth < 1) depth = 1;
    for (int k = 1; k < depth; ++k) {
        llvm::Value* c = llvm::ConstantInt::get(i64, (uint64_t)rng());
        z = b.CreateAdd(z, id0(c, z));   // id0(c,z) == 0, so z stays 0
    }
    return z;
}

// An always-false predicate: (mbaZero != 0).  prodOut is a non-constant value for the
// decoy to consume.  depth scales with the density knob (F73-17).
static llvm::Value* opaquePredicate(llvm::IRBuilder<>& b, llvm::Value* x, int depth,
                                    std::mt19937_64& rng, llvm::Value*& prodOut) {
    auto* i64 = x->getType();
    // second input derived from x so the whole tangle is non-constant (F73-12)
    llvm::Value* bb = b.CreateXor(x, llvm::ConstantInt::get(i64, (uint64_t)rng() | 1), "obf.b");
    llvm::Value* z  = mbaZero(b, x, bb, depth, rng);
    prodOut = b.CreateAdd(z, x, "obf.prod");   // == x at run time, non-constant
    return b.CreateICmpNE(z, llvm::ConstantInt::get(i64, 0), "obf.p");   // always false
}

// spec/73 §2, stage 3 (entanglement).  A pruned opaque branch leaves the live code
// untouched, so a solver that proves the predicate dead can drop it safely.  To deny
// that, weave the MBA-zero into the live dataflow: for a live integer value v, replace
// it with (v + z) where z is a fresh MBA-zero (F73-12a) — identical at run time (z==0,
// F73-13), but now the real result depends on the MBA computation, so a tool cannot
// remove it without first proving z==0.  Standard RAUW idiom with the self-reference
// fixed up afterwards.
static void entangleFunction(llvm::Function& F, llvm::LLVMContext& C,
                             std::mt19937_64& rng, llvm::GlobalVariable* g,
                             int depth, int maxSites) {
    auto* i64 = llvm::Type::getInt64Ty(C);
    std::vector<llvm::Instruction*> cands;
    for (auto& BB : F)
        for (auto& I : BB) {
            if (llvm::isa<llvm::PHINode>(I) || I.isTerminator() || I.isEHPad()) continue;
            llvm::Type* t = I.getType();
            if (!t->isIntegerTy()) continue;
            unsigned bw = t->getIntegerBitWidth();
            if (bw < 8 || bw > 64 || I.use_empty()) continue;
            cands.push_back(&I);
        }
    std::shuffle(cands.begin(), cands.end(), rng);
    int n = 0;
    for (llvm::Instruction* I : cands) {
        if (n >= maxSites) break;
        llvm::Instruction* ip = I->getNextNode();   // I is not a PHI/terminator
        if (!ip) continue;
        llvm::IRBuilder<> b(ip);
        llvm::LoadInst* x = b.CreateLoad(i64, g, "ent.x");
        x->setVolatile(true);
        llvm::Value* bb = b.CreateXor(x, llvm::ConstantInt::get(i64, (uint64_t)rng() | 1), "ent.b");
        llvm::Value* z  = mbaZero(b, x, bb, depth, rng);           // == 0
        if (I->getType() != i64) z = b.CreateTrunc(z, I->getType(), "ent.z");
        llvm::Value* sum = b.CreateAdd(I, z, "ent.v");             // == I
        I->replaceAllUsesWith(sum);
        llvm::cast<llvm::Instruction>(sum)->setOperand(0, I);      // undo the self-reference
        ++n;
    }
}

void obfuscateFunction(llvm::Function& F, llvm::Module& M, llvm::LLVMContext& C,
                       uint64_t seed, int level, int density) {
    if (level < 2 || F.isDeclaration()) return;

    std::mt19937_64 rng(seed ^ std::hash<std::string>{}(F.getName().str()));
    auto* i64 = llvm::Type::getInt64Ty(C);
    llvm::GlobalVariable* g = opaqueState(M, C, seed);

    // spec/73 F73-14/stage 3: entangle the MBA-zero into live values first, on the
    // still-simple CFG.  Site count scales with density (low 2 / medium 4 / high 8).
    int entDepth = (density >= 3) ? 5 : (density <= 1) ? 2 : 3;
    int entSites = (density >= 3) ? 8 : (density <= 1) ? 2 : 4;
    entangleFunction(F, C, rng, g, entDepth, entSites);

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
            // MBA depth scales with density (F73-17): low=2, medium=3, high=5.
            int mbaDepth = (density >= 3) ? 5 : (density <= 1) ? 2 : 3;
            llvm::Value* prod = nullptr;
            llvm::Value* pred = opaquePredicate(b, x, mbaDepth, rng, prod);   // always false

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
