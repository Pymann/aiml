// spec/73 §2 — opaque-branch obfuscation.  See obfuscate.h for the contract.
#include "obfuscate.h"

#include <array>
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
    const char* const name = "__aiml_obf_state";
    if (auto* const g = M.getNamedGlobal(name); g != nullptr) { return g; }
    auto* const i64 = llvm::Type::getInt64Ty(C);
    return new llvm::GlobalVariable(
        M, i64, /*isConstant=*/false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantInt::get(i64, seed != 0 ? seed : 0x9E3779B97F4A7C15ULL), name);
}

// spec/73 §2, stage 2 (MBA).  The stage-1 predicate ((x*(x+1))&1)==1 is a *known*
// identity an SMT solver proves UNSAT in one step, so a symbolic deobfuscator prunes
// the branch at only a constant cost (see the decompile-cost measurement).  To make
// that attacker work harder the predicate is now a mixed boolean-arithmetic (MBA)
// tangle that evaluates to zero for every input but that naive simplifiers cannot
// reduce and a solver must grind through.
//
// Stage 4 — a value provably 0 at run time, with RANDOMISED STRUCTURE.  A fixed
// identity (stage 2/3) is a single peephole a source-informed attacker matches and
// deletes; worse, because its value is independent of any input, the attacker can pin
// the scaffold global to a constant and let -O2 fold it all away.  Stage 4 answers both:
//
//  (1) z is composed from a family of zero-*templates* and zero-preserving *combinators*
//      chosen by the seed, so the structure differs per site and no finite pattern set
//      matches — the attacker must run a general algebraic/MBA simplifier.  It is correct
//      BY CONSTRUCTION: each template is an exact bitvector identity and each combinator
//      maps 0 -> 0, so z == 0 for all operand values, whatever structure is drawn (no
//      solver needed to trust it, and behaviour is always preserved, F73-18).
//  (2) operands are drawn from a pool that includes genuine runtime values (function
//      arguments, the live value being entangled), so pinning the global no longer makes
//      the expression constant-foldable.
static llvm::Value* polyPick(llvm::IRBuilder<>& b, std::vector<llvm::Value*>& pool,
                             std::mt19937_64& rng) {
    auto* const i64 = llvm::Type::getInt64Ty(b.getContext());
    const uint32_t k = static_cast<unsigned>((rng() % (pool.size() + 2)));
    if (k < pool.size()) { return pool[k]; }
    return llvm::ConstantInt::get(i64, static_cast<uint64_t>(rng()));   // else a random constant
}
// One exact zero-identity over two drawn operands.
static llvm::Value* zeroTemplate(llvm::IRBuilder<>& b, std::vector<llvm::Value*>& pool,
                                 std::mt19937_64& rng) {
    auto* const i64 = llvm::Type::getInt64Ty(b.getContext());
    const auto one = llvm::ConstantInt::get(i64, 1);
    const auto allOnes = llvm::ConstantInt::get(i64, ~0ULL);
    llvm::Value* const a = polyPick(b, pool, rng);
    llvm::Value* const y = polyPick(b, pool, rng);
    switch (rng() % 5) {
      case 0:  // (a+y) - ((a^y) + ((a&y)<<1))
        return b.CreateSub(b.CreateAdd(a, y),
                 b.CreateAdd(b.CreateXor(a, y), b.CreateShl(b.CreateAnd(a, y), one)));
      case 1:  // (a|y) - (a&y) - (a^y)
        return b.CreateSub(b.CreateSub(b.CreateOr(a, y), b.CreateAnd(a, y)), b.CreateXor(a, y));
      case 2:  // (a+y) - (a|y) - (a&y)
        return b.CreateSub(b.CreateSub(b.CreateAdd(a, y), b.CreateOr(a, y)), b.CreateAnd(a, y));
      case 3:  // (a-y) - (a + ~y + 1)        [ -y == ~y + 1 ]
        return b.CreateSub(b.CreateSub(a, y),
                 b.CreateAdd(b.CreateAdd(a, b.CreateXor(y, allOnes)), one));
      default: // (a<<1) - (a + a)
        return b.CreateSub(b.CreateShl(a, one), b.CreateAdd(a, a));
    }
}
// Stage 5 — a PARAMETERISED linear-MBA zero: a random integer combination of bitwise
// basis functions that is identically 0.  Unlike the fixed templates, the coefficients
// are arbitrary, so the result is not a named identity a finite peephole set can match;
// a source-informed attacker must run a general linear-MBA simplifier (null-space
// analysis) to see it is zero.  Correct by construction AND verified at compile time:
// over the basis {x, y, x&y, x|y, x^y} the truth-table columns (rows 00,01,10,11) are
//   x=[0,0,1,1]  y=[0,1,0,1]  x&y=[0,0,0,1]  x|y=[0,1,1,1]  x^y=[0,1,1,0]
// and two independent null relations are
//   R1 =  x + y - 2(x&y) - (x^y)        -> [ 1, 1,-2, 0,-1]
//   R2 = (x|y) + (x&y) - x - y          -> [-1,-1, 1, 1, 0]
// Any integer alpha*R1 + beta*R2 is identically 0; we verify sum c_i*col_i == 0 on every
// row before emitting, and fall back to a plain template if (somehow) it does not hold.
static llvm::Value* linearMbaZero(llvm::IRBuilder<>& b, std::vector<llvm::Value*>& pool,
                                  std::mt19937_64& rng) {
    static const int32_t col[5][4] = {{0,0,1,1},{0,1,0,1},{0,0,0,1},{0,1,1,1},{0,1,1,0}};
    static const std::array<int32_t, 5> R1 = { 1, 1,-2, 0,-1};
    static const std::array<int32_t, 5> R2 = {-1,-1, 1, 1, 0};
    intptr_t a = static_cast<intptr_t>((rng() % 9)) - 4;
    const intptr_t be = static_cast<intptr_t>((rng() % 9)) - 4;        // [-4,4]
    if (a == 0 && be == 0) { a = 1; }
    std::array<intptr_t, 5> c{};
    for (int32_t i = 0; i < 5; ++i) { c[i] = a * R1[i] + be * R2[i]; }
    // verify identically zero on every truth-table row
    for (int32_t r = 0; r < 4; ++r) {
        intptr_t s = 0; for (int32_t i = 0; i < 5; ++i) { s += c[i] * col[i][r]; }
        if (s != 0) { return zeroTemplate(b, pool, rng); }                 // safety net
    }
    auto* const i64 = llvm::Type::getInt64Ty(b.getContext());
    llvm::Value* const x = polyPick(b, pool, rng);
    llvm::Value* const y = polyPick(b, pool, rng);
    std::array<llvm::Value*, 5> e = { x, y, b.CreateAnd(x, y), b.CreateOr(x, y), b.CreateXor(x, y) };
    llvm::Value* acc = llvm::ConstantInt::get(i64, 0);
    for (int32_t i = 0; i < 5; ++i) {
        if (c[i] == 0) { continue; }
        llvm::Value* const term = b.CreateMul(e[i], llvm::ConstantInt::get(i64, static_cast<uint64_t>(static_cast<int64_t>(c[i]))));
        acc = b.CreateAdd(acc, term);
    }
    return acc;   // == 0, verified
}

// A zero sub-expression: a fixed template or a parameterised linear-MBA zero (stage 5).
static llvm::Value* someZero(llvm::IRBuilder<>& b, std::vector<llvm::Value*>& pool,
                             std::mt19937_64& rng) {
    return ((rng() % 2) != 0) ? linearMbaZero(b, pool, rng) : zeroTemplate(b, pool, rng);
}

// A structurally-random expression equal to 0; `steps` grows it (and the diversity).
static llvm::Value* polyZero(llvm::IRBuilder<>& b, std::vector<llvm::Value*>& pool,
                             int32_t steps, std::mt19937_64& rng) {
    auto* const i64 = llvm::Type::getInt64Ty(b.getContext());
    llvm::Value* z = someZero(b, pool, rng);
    if (steps < 1) { steps = 1; }
    for (int32_t k = 0; k < steps; ++k) {
        switch (rng() % 6) {
          case 0: z = b.CreateAdd(z, someZero(b, pool, rng)); break;  // 0 + 0
          case 1: z = b.CreateSub(z, someZero(b, pool, rng)); break;  // 0 - 0
          case 2: z = b.CreateXor(z, someZero(b, pool, rng)); break;  // 0 ^ 0
          case 3: z = b.CreateMul(z, polyPick(b, pool, rng));     break;  // 0 * u
          case 4: z = b.CreateAnd(z, polyPick(b, pool, rng));     break;  // 0 & u
          default: z = b.CreateShl(z, llvm::ConstantInt::get(i64, 1 + (rng() % 31))); break; // 0 << k
        }
    }
    return z;   // == 0, by construction
}

// An always-false predicate: (polyZero != 0).  prodOut is a non-constant value for the
// decoy to consume.  steps scales with the density knob (F73-17).
static llvm::Value* opaquePredicate(llvm::IRBuilder<>& b, std::vector<llvm::Value*>& pool,
                                    int32_t steps, std::mt19937_64& rng, llvm::Value*& prodOut) {
    auto* const i64 = llvm::Type::getInt64Ty(b.getContext());
    llvm::Value* const z = polyZero(b, pool, steps, rng);
    prodOut = b.CreateAdd(z, polyPick(b, pool, rng), "obf.prod");        // non-constant
    return b.CreateICmpNE(z, llvm::ConstantInt::get(i64, 0), "obf.p");   // always false
}

// i64-typed values that dominate the whole function: its integer arguments, widened to
// i64.  These are genuine runtime inputs for the operand pool (defeats global pinning).
static std::vector<llvm::Value*> runtimePool(llvm::Function& F, llvm::IRBuilder<>& b) {
    auto* const i64 = llvm::Type::getInt64Ty(F.getContext());
    std::vector<llvm::Value*> pool;
    for (auto& a : F.args()) {
        if (a.getType()->isIntegerTy()) {
            const uint32_t bw = a.getType()->getIntegerBitWidth();
            if (bw == 64) { pool.push_back(&a); }
            else if (bw >= 8 && bw < 64) { pool.push_back(b.CreateZExt(&a, i64)); } else { /* no other case */ }
        }
    }
    return pool;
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
                             int32_t depth, int32_t maxSites) {
    auto* const i64 = llvm::Type::getInt64Ty(C);
    std::vector<llvm::Instruction*> cands;
    for (auto& BB : F) {
        for (auto& I : BB) {
            if (llvm::isa<llvm::PHINode>(I) || I.isTerminator() || I.isEHPad()) { continue; }
            llvm::Type* const t = I.getType();
            if (!t->isIntegerTy()) { continue; }
            const uint32_t bw = t->getIntegerBitWidth();
            if (bw < 8 || bw > 64 || I.use_empty()) { continue; }
            cands.push_back(&I);
        }
    }
    std::shuffle(cands.begin(), cands.end(), rng);
    int32_t n = 0;
    for (llvm::Instruction* I : cands) {
        if (n >= maxSites) { break; }
        llvm::Instruction* const ip = I->getNextNode();   // I is not a PHI/terminator
        if (ip == nullptr) { continue; }
        llvm::IRBuilder<> b(ip);
        llvm::LoadInst* x = b.CreateLoad(i64, g, "ent.x");
        x->setVolatile(true);
        // Operand pool: runtime args + the scaffold load.  NOT I itself — z feeds
        // (v = I + z) and the RAUW below would turn a use of I inside z into a cycle.
        std::vector<llvm::Value*> pool = runtimePool(F, b);
        pool.push_back(x);
        llvm::Value* z  = polyZero(b, pool, depth, rng);           // == 0, by construction
        if (I->getType() != i64) { z = b.CreateTrunc(z, I->getType(), "ent.z"); }
        llvm::Value* const sum = b.CreateAdd(I, z, "ent.v");             // == I
        I->replaceAllUsesWith(sum);
        llvm::cast<llvm::Instruction>(sum)->setOperand(0, I);      // undo the self-reference
        ++n;
    }
}

void obfuscateFunction(llvm::Function& F, llvm::Module& M, llvm::LLVMContext& C,
                       uint64_t seed, int32_t level, int32_t density) {
    if (level < 2 || F.isDeclaration()) { return; }

    std::mt19937_64 rng(seed ^ std::hash<std::string>{}(F.getName().str()));
    auto* const i64 = llvm::Type::getInt64Ty(C);
    llvm::GlobalVariable* const g = opaqueState(M, C, seed);

    // spec/73 F73-14/stage 3: entangle the MBA-zero into live values first, on the
    // still-simple CFG.  Site count scales with density (low 2 / medium 4 / high 8).
    const int32_t entDepth = (density >= 3) ? 5 : (density <= 1) ? 2 : 3;
    const int32_t entSites = (density >= 3) ? 8 : (density <= 1) ? 2 : 4;
    entangleFunction(F, C, rng, g, entDepth, entSites);

    // Snapshot eligible blocks: only plain branch/return terminators, no EH
    // pads (F73-18 — never touch unwinding).
    std::vector<llvm::BasicBlock*> blocks;
    for (auto& BB : F) {
        llvm::Instruction* const term = BB.getTerminator();
        if (term == nullptr) { continue; }
        if (!llvm::isa<llvm::BranchInst>(term) && !llvm::isa<llvm::ReturnInst>(term)) { continue; }
        if (BB.isLandingPad()) { continue; }
        bool pad = false;
        for (auto& I : BB) { if (I.isEHPad()) { pad = true; break; } }
        if (pad) { continue; }
        blocks.push_back(&BB);
    }
    if (blocks.empty()) { return; }

    const int32_t stride   = (density <= 1) ? 2 : 1;   // low: every other block
    const int32_t perBlock = (density >= 3) ? 2 : 1;   // high: twice per block
    // Size budget (F73-17): cap total insertions relative to the block count.
    const size_t cap = blocks.size() * 2 + 4;
    size_t inserted = 0;

    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        if (stride == 2 && ((bi % 2) != 0)) { continue; }
        llvm::BasicBlock* BB = blocks[bi];
        for (int32_t k = 0; k < perBlock && inserted < cap; ++k) {
            llvm::Instruction* const term = BB->getTerminator();
            // Split before the terminator: BB | cont{terminator}.  splitBasicBlock
            // rewires successor PHIs to cont for us.
            llvm::BasicBlock* const cont = BB->splitBasicBlock(term, "obf.cont");
            llvm::Instruction* const uncond = BB->getTerminator();  // the fresh `br cont`

            llvm::IRBuilder<> b(uncond);
            llvm::LoadInst* x = b.CreateLoad(i64, g, "obf.x");
            x->setVolatile(true);
            // steps scale with density (F73-17): low=2, medium=3, high=5.
            const int32_t steps = (density >= 3) ? 5 : (density <= 1) ? 2 : 3;
            std::vector<llvm::Value*> pool = runtimePool(F, b);   // runtime args ...
            pool.push_back(x);                                    // ... + the scaffold load
            llvm::Value* prod = nullptr;
            llvm::Value* const pred = opaquePredicate(b, pool, steps, rng, prod);   // always false

            // Cold decoy — looks like real work, touches nothing observable
            // (F73-15a): arithmetic over the live value, left in a volatile
            // store to our own scaffold global so the back end keeps it.
            llvm::BasicBlock* const cold = llvm::BasicBlock::Create(C, "obf.cold", &F, cont);
            {
                llvm::IRBuilder<> cb(cold);
                llvm::Value* d = cb.CreateXor(prod, llvm::ConstantInt::get(i64, static_cast<uint64_t>(rng())), "obf.d");
                d = cb.CreateMul(d, llvm::ConstantInt::get(i64, (static_cast<uint64_t>(rng()) | 1)), "obf.d2");
                cb.CreateStore(d, g)->setVolatile(true);
                static_cast<void>(cb.CreateBr(cont));
            }

            // Replace `br cont` with `br p, cold, cont`, weighted so cold is
            // unlikely → the back end lays it out of line, off the hot path
            // (F73-11).
            llvm::MDBuilder mdb(C);
            auto* condbr = llvm::BranchInst::Create(cold, cont, pred);
            llvm::ReplaceInstWithInst(uncond, condbr);
            condbr->setMetadata(llvm::LLVMContext::MD_prof,
                                mdb.createBranchWeights(1, 1U << 20));

            ++inserted;
            BB = cont;   // chain further insertions down the tail
        }
    }
}

} // namespace aiml
