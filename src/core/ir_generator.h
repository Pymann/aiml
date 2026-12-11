#pragma once
#include <vector>
#include <string>
#include <cstdint>
#include <memory>

class CompilerContext;

namespace AIML {

    // Opaque wrappers to isolate LLVM from the rest of the compiler
    struct IRType;
    struct IRValue { 
        IRValue() = default;
        IRValue(const IRValue&) = delete;
        IRValue& operator=(const IRValue&) = delete;
        IRValue(IRValue&&) = delete;
        IRValue& operator=(IRValue&&) = delete;
        virtual ~IRValue() = default; 
        virtual void* getRawPtr() = 0; 
        virtual IRType* getType() = 0;
    };
    struct IRType { 
        IRType() = default;
        IRType(const IRType&) = delete;
        IRType& operator=(const IRType&) = delete;
        IRType(IRType&&) = delete;
        IRType& operator=(IRType&&) = delete;
        virtual ~IRType() = default; 
        virtual void* getRawPtr() = 0; 
        virtual bool isPointer() = 0;
        virtual bool isInteger() = 0;
        virtual bool isStruct() = 0;
    };
    struct IRBlock { 
        IRBlock() = default;
        IRBlock(const IRBlock&) = delete;
        IRBlock& operator=(const IRBlock&) = delete;
        IRBlock(IRBlock&&) = delete;
        IRBlock& operator=(IRBlock&&) = delete;
        virtual ~IRBlock() = default; 
        virtual void* getRawPtr() = 0; 
    };

    class IRGenerator {
    public:
         IRGenerator() = default;
         IRGenerator(const IRGenerator&) = delete;
         IRGenerator& operator=(const IRGenerator&) = delete;
         IRGenerator(IRGenerator&&) = delete;
         IRGenerator& operator=(IRGenerator&&) = delete;
         virtual ~IRGenerator() = default;
         
         // --- Types ---
         virtual IRType* getInt32Ty() = 0;
         virtual IRType* getInt64Ty() = 0;
         virtual IRType* getInt8Ty() = 0;
         virtual IRType* getVoidTy() = 0;
         virtual IRType* getPointerTy() = 0;
         virtual IRType* resolveType(const std::string& typeName) = 0;

         // --- Constants ---
         virtual IRValue* getInt32(int32_t value) = 0;
         virtual IRValue* getInt64(uint64_t value) = 0;
         virtual IRValue* createGlobalStringPtr(const std::string& str) = 0;

         // --- Instructions ---
         virtual IRValue* createAdd(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createSub(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createMul(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createSDiv(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createSRem(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;

         // Logic
         virtual IRValue* createICmpEQ(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createICmpNE(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createICmpSLT(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createICmpSGT(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createICmpSLE(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createICmpSGE(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;

         virtual IRValue* createAnd(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createOr(IRValue* lhs, IRValue* rhs, const std::string& name = "") = 0;
         virtual IRValue* createNot(IRValue* val, const std::string& name = "") = 0;

         // Memory
         virtual IRValue* createAlloca(IRType* type, const std::string& name = "") = 0;
         virtual IRValue* createLoad(IRType* type, IRValue* ptr, const std::string& name = "") = 0;
         virtual IRValue* createStore(IRValue* val, IRValue* ptr) = 0;
         virtual IRValue* createGEP(IRType* type, IRValue* ptr, const std::vector<IRValue*>& idxList, const std::string& name = "") = 0;
         virtual IRValue* createStructGEP(IRType* type, IRValue* ptr, uint32_t idx, const std::string& name = "") = 0;

         // Control Flow
         virtual IRValue* createFunction(const std::string& name, IRType* retTy, const std::vector<IRType*>& argTys) = 0;
         virtual IRValue* getFunctionArg(IRValue* func, uint32_t idx) = 0;
         virtual void setPersonalityFunction(IRValue* func, IRValue* persFn) = 0;
         virtual IRValue* createCall(const std::string& funcName, const std::vector<IRValue*>& args, const std::string& name = "") = 0;
         virtual IRValue* createCall(IRValue* func, const std::vector<IRValue*>& args, const std::string& name = "") = 0;
         virtual IRValue* createInvoke(const std::string& funcName, IRBlock* normalBlock, IRBlock* unwindBlock, const std::vector<IRValue*>& args, const std::string& name = "") = 0;
         virtual void createBr(IRBlock* dest) = 0;
         virtual void createCondBr(IRValue* cond, IRBlock* trueBlock, IRBlock* falseBlock) = 0;
         virtual void createRet(IRValue* val = nullptr) = 0;
         virtual void createUnreachable() = 0;
         
         // Exceptions
         virtual IRValue* createLandingPad(IRType* type, uint32_t numClauses, const std::string& name = "") = 0;
         virtual void addClauseToLandingPad(IRValue* landingPad, IRValue* clauseVal) = 0;
         virtual void setCleanupToLandingPad(IRValue* landingPad, bool isCleanup) = 0;
         virtual IRValue* createExtractValue(IRValue* agg, uint32_t idx, const std::string& name = "") = 0;
         virtual bool hasPersonalityFunction() = 0;
         virtual void setPersonalityFunction(IRValue* func) = 0;
         virtual IRValue* getPersonalityFunction() = 0;

         // Casting
         virtual IRValue* createBitCast(IRValue* val, IRType* destTy, const std::string& name = "") = 0;
         virtual IRValue* createIntCast(IRValue* val, IRType* destTy, bool isSigned, const std::string& name = "") = 0;
         virtual IRValue* createZExt(IRValue* val, IRType* destTy, const std::string& name = "") = 0;
         virtual IRValue* createSExt(IRValue* val, IRType* destTy, const std::string& name = "") = 0;

         // Blocks
         virtual IRBlock* createBasicBlock(const std::string& name) = 0;
         virtual void setInsertPoint(IRBlock* block) = 0;
         virtual IRBlock* getInsertBlock() = 0;
         
         // Migration Helpers (Side-by-side transition)
         virtual IRValue* wrap(void* llvmValue) = 0;
         virtual IRType* wrapType(void* llvmType) = 0;
         virtual IRBlock* wrapBlock(void* llvmBlock) = 0;
         virtual void* unwrap(IRValue* val) = 0;
         virtual void* unwrapType(IRType* type) = 0;
         virtual void* unwrapBlock(IRBlock* block) = 0;
    };

    std::unique_ptr<IRGenerator> createLLVMGenerator(CompilerContext& ctx);

} // namespace AIML
