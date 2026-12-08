#include "list_impl.h"
#include "../sys/collection_runtime.h"   // AIML_SORT_* kinds
#include <iostream>

namespace ListImpl {

    llvm::StructType* getListStructType(CompilerContext& ctx) {
        // Look up or create "GenericList" in THIS context.
        // NOTE: Do NOT use a static variable here — each LLVMContext is independent
        // (separate sub-compiler instances each have their own context), so a static
        // pointer from a previous context would be a dangling reference.
        llvm::StructType* t = llvm::StructType::getTypeByName(ctx.context, "GenericList");
        if (!t) {
            t = llvm::StructType::create(ctx.context, {
                ctx.builder.getInt32Ty(), // size
                ctx.builder.getInt32Ty(), // capacity
                llvm::PointerType::get(ctx.context, 0) // data (opaque ptr)
            }, "GenericList");
        }
        return t;
    }

    void initList(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType, int initialCapacity) {
        llvm::Type* sz  = ctx.getSizeType();
        llvm::Type* ptrTy = llvm::PointerType::get(ctx.context, 0);

        llvm::StructType* structType = getListStructType(ctx);

        // 1. Set Size = 0
        llvm::Value* sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        ctx.builder.CreateStore(ctx.builder.getInt32(0), sizePtr);

        // 2. Set Capacity = initialCapacity
        llvm::Value* capPtr = ctx.builder.CreateStructGEP(structType, listPtr, 1, "capPtr");
        ctx.builder.CreateStore(ctx.builder.getInt32(initialCapacity), capPtr);

        // 3. Malloc Data. All size arithmetic uses size_t (i64 on x86_64,
        // i32 on wasm32) so the malloc call signature matches. The
        // earlier hardcoded i64 silently produced an `unreachable` stub
        // on wasm32 because the malloc arg type didn't match the
        // declaration. Same class of bug as the 2026-05-15 memcpy fix.
        llvm::Value* onePtr = ctx.builder.CreateConstInBoundsGEP1_32(
            elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
        llvm::Value* elemSize = ctx.builder.CreatePtrToInt(onePtr, sz);

        llvm::Value* sizeVal = ctx.builder.getInt32(initialCapacity);
        llvm::Value* totalSize = ctx.builder.CreateMul(
            elemSize, ctx.builder.CreateZExtOrTrunc(sizeVal, sz));

        llvm::Function* mallocFunc = ctx.getFunction("malloc", ptrTy, {sz});
        llvm::Value* dataVoidPtr = ctx.builder.CreateCall(mallocFunc, {totalSize});

        llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        ctx.builder.CreateStore(dataVoidPtr, dataPtrMember);
    }
    
    void push(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* val) {
        llvm::StructType* structType = getListStructType(ctx);
        // spec/71 §5 (F71-2): one more element must fit the .capacity; nothing changes otherwise.
        checkCapacityLazy(ctx, listPtr, [&]() {
            return ctx.builder.CreateAdd(getSize(ctx, listPtr), ctx.builder.getInt32(1), "cap_next"); });
        
        llvm::Value* sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        llvm::Value* capPtr = ctx.builder.CreateStructGEP(structType, listPtr, 1, "capPtr");
        
        llvm::Value* sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "size");
        llvm::Value* capVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), capPtr, "capacity");
        
        // Check if Size == Capacity
        llvm::Function* parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* growBB = llvm::BasicBlock::Create(ctx.context, "grow", parentFunc);
        llvm::BasicBlock* contBB = llvm::BasicBlock::Create(ctx.context, "cont", parentFunc);
        
        llvm::Value* isFull = ctx.builder.CreateICmpEQ(sizeVal, capVal);
        ctx.builder.CreateCondBr(isFull, growBB, contBB);
        
        // Grow Block
        ctx.builder.SetInsertPoint(growBB);
        {
            llvm::Value* doubled = ctx.builder.CreateMul(capVal, ctx.builder.getInt32(2));
            llvm::Value* minCap = ctx.builder.getInt32(4);
            llvm::Value* newCap = ctx.builder.CreateSelect(
                ctx.builder.CreateICmpSGT(doubled, ctx.builder.getInt32(0)), doubled, minCap);
            ctx.builder.CreateStore(newCap, capPtr);
            
            llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
            llvm::Value* oldData = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember);
            
            llvm::Type* sz = ctx.getSizeType();
            llvm::Type* elemType = val->getType();
            llvm::Value* onePtr = ctx.builder.CreateConstInBoundsGEP1_32(elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
            llvm::Value* elemSize = ctx.builder.CreatePtrToInt(onePtr, sz);
            llvm::Value* totalNewSize = ctx.builder.CreateMul(elemSize, ctx.builder.CreateZExtOrTrunc(newCap, sz));

            llvm::Function* reallocFunc = ctx.getFunction("realloc", llvm::PointerType::get(ctx.context, 0),
                {llvm::PointerType::get(ctx.context, 0), sz});

            llvm::Value* newData = ctx.builder.CreateCall(reallocFunc, {oldData, totalNewSize});
            ctx.builder.CreateStore(newData, dataPtrMember);
            
            ctx.builder.CreateBr(contBB);
        }
        
        // Continue Block
        ctx.builder.SetInsertPoint(contBB);
        
        llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
        
        llvm::Value* destPtr = ctx.builder.CreateInBoundsGEP(val->getType(), dataBase, sizeVal);
        ctx.builder.CreateStore(val, destPtr);
        
        llvm::Value* newSize = ctx.builder.CreateAdd(sizeVal, ctx.builder.getInt32(1));
        ctx.builder.CreateStore(newSize, sizePtr);
    }

    void pushDeepCopyModel(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* srcAddr,
                           llvm::Type* elemType, llvm::Value* serNodes, int serCount) {
        // Append a zero-initialised slot (reuse push's grow/append), then deep-copy the source
        // model into it. The zeroed slot satisfies aiml_ser_deep_copy's "dst all-NULL" precondition.
        push(ctx, listPtr, llvm::Constant::getNullValue(elemType));
        llvm::StructType* st = getListStructType(ctx);
        llvm::Value* sizePtr = ctx.builder.CreateStructGEP(st, listPtr, 0, "sizePtr");
        llvm::Value* sizeNow = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "size");
        llvm::Value* idx = ctx.builder.CreateSub(sizeNow, ctx.builder.getInt32(1), "lastIdx");
        llvm::Value* slot = getElementPtr(ctx, listPtr, idx, elemType);
        llvm::Type* p = llvm::PointerType::get(ctx.context, 0);
        llvm::Function* dc = ctx.getFunction("aiml_ser_deep_copy", ctx.builder.getVoidTy(),
            {p, p, p, ctx.builder.getInt32Ty()});
        ctx.builder.CreateCall(dc, { slot, srcAddr, serNodes, ctx.builder.getInt32(serCount) });
    }

    llvm::Value* pop(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType) {
        llvm::StructType* structType = getListStructType(ctx);

        llvm::Value* sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        llvm::Value* sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "size");
        
        llvm::Value* newSize = ctx.builder.CreateSub(sizeVal, ctx.builder.getInt32(1));
        ctx.builder.CreateStore(newSize, sizePtr);
        
        llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
        
        llvm::Value* slotPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, newSize);
        return ctx.builder.CreateLoad(elemType, slotPtr, "poppedVal");
    }

    llvm::Value* get(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, llvm::Type* elemType) {
        llvm::StructType* structType = getListStructType(ctx);
        
        llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
        
        llvm::Value* slotPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, indexVal);
        return ctx.builder.CreateLoad(elemType, slotPtr, "getVal");
    }

    void checkIndex(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, bool allowEnd) {
        checkBounds(ctx, indexVal, getSize(ctx, listPtr), allowEnd);
    }

    void checkBounds(CompilerContext& ctx, llvm::Value* indexVal, llvm::Value* len, bool allowEnd) {
        llvm::Type* i32 = ctx.builder.getInt32Ty();
        llvm::Value* idx = indexVal->getType() == i32 ? indexVal : ctx.builder.CreateSExtOrTrunc(indexVal, i32);
        llvm::Value* size = len->getType() == i32 ? len : ctx.builder.CreateSExtOrTrunc(len, i32);
        llvm::Value* below = ctx.builder.CreateICmpSLT(idx, ctx.builder.getInt32(0), "idx_neg");
        llvm::Value* above = allowEnd ? ctx.builder.CreateICmpSGT(idx, size, "idx_past")
                                      : ctx.builder.CreateICmpSGE(idx, size, "idx_past");
        llvm::Type* p = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* bad = ctx.builder.CreateOr(below, above, "idx_bad");
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        auto* msgBB = llvm::BasicBlock::Create(ctx.context, "idx_msg", pf);
        auto* okBB  = llvm::BasicBlock::Create(ctx.context, "idx_fine", pf);
        ctx.builder.CreateCondBr(bad, msgBB, okBB);
        ctx.builder.SetInsertPoint(msgBB);       // the message is built only on the failing path
        llvm::Value* msg = ctx.builder.CreateCall(ctx.getFunction("aiml_index_message", p, {i32, i32}), {idx, size});
        AIML::AST::aimlEmitThrowIf(ctx, ctx.builder.getTrue(), "IndexOutOfBoundsException", msg);
        ctx.builder.CreateBr(okBB);
        ctx.builder.SetInsertPoint(okBB);
    }

    static llvm::Value* capActive(CompilerContext& ctx) {
        llvm::Type* i32 = ctx.builder.getInt32Ty();
        llvm::GlobalVariable* g = ctx.module().getNamedGlobal("aiml_cap_active");
        if (!g) { g = new llvm::GlobalVariable(ctx.module(), i32, false,
                                             llvm::GlobalValue::ExternalLinkage, nullptr, "aiml_cap_active"); }
        return ctx.builder.CreateLoad(i32, g, "cap_active");
    }

    // A compiler-synthesized helper (__aiml_deser_*, __aiml_ser_*, …) is emitted while a user
    // function is being compiled: a throw there would unwind with THAT function's cleanups (IR
    // that does not verify).  Helpers only fill containers they created themselves — never one
    // with a capacity — so they skip the check.
    static bool inSynthesizedHelper(CompilerContext& ctx) {
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        return pf->hasInternalLinkage() && pf->getName().starts_with("__aiml_");
    }

    void checkCapacityLazy(CompilerContext& ctx, llvm::Value* container,
                           const std::function<llvm::Value*()>& newLen) {
        llvm::Type* i32 = ctx.builder.getInt32Ty();
        llvm::Type* p = llvm::PointerType::get(ctx.context, 0);
        if (inSynthesizedHelper(ctx)) { return; }
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        auto* askBB = llvm::BasicBlock::Create(ctx.context, "cap_ask", pf);
        auto* msgBB = llvm::BasicBlock::Create(ctx.context, "cap_msg", pf);
        auto* okBB  = llvm::BasicBlock::Create(ctx.context, "cap_fine", pf);
        ctx.builder.CreateCondBr(ctx.builder.CreateICmpNE(capActive(ctx), ctx.builder.getInt32(0)), askBB, okBB);
        ctx.builder.SetInsertPoint(askBB);
        llvm::Value* c = ctx.builder.CreateBitCast(container, p);
        llvm::Value* n = newLen();
        if (n->getType() != i32) { n = ctx.builder.CreateSExtOrTrunc(n, i32); }
        llvm::Value* over = ctx.builder.CreateCall(ctx.getFunction("aiml_cap_exceeds", i32, {p, i32}), {c, n});
        ctx.builder.CreateCondBr(ctx.builder.CreateICmpNE(over, ctx.builder.getInt32(0)), msgBB, okBB);
        ctx.builder.SetInsertPoint(msgBB);
        llvm::Value* msg = ctx.builder.CreateCall(ctx.getFunction("aiml_capacity_message", p, {i32, p}), {n, c});
        AIML::AST::aimlEmitThrowIf(ctx, ctx.builder.getTrue(), "CapacityExceededException", msg);
        ctx.builder.CreateBr(okBB);
        ctx.builder.SetInsertPoint(okBB);
    }

    void checkCapacity(CompilerContext& ctx, llvm::Value* container, llvm::Value* newLen) {
        checkCapacityLazy(ctx, container, [newLen]() { return newLen; });
    }

    llvm::Value* getCapacity(CompilerContext& ctx, llvm::Value* container) {
        llvm::Type* i32 = ctx.builder.getInt32Ty();
        llvm::Type* p = llvm::PointerType::get(ctx.context, 0);
        return ctx.builder.CreateCall(ctx.getFunction("aiml_cap_get", i32, {p}),
                                      {ctx.builder.CreateBitCast(container, p)}, "capacity");
    }

    void setCapacity(CompilerContext& ctx, llvm::Value* container, llvm::Value* n, llvm::Value* len) {
        llvm::Type* i32 = ctx.builder.getInt32Ty();
        llvm::Type* p = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* c = ctx.builder.CreateBitCast(container, p);
        llvm::Value* nn = n->getType() == i32 ? n : ctx.builder.CreateSExtOrTrunc(n, i32);
        llvm::Value* ll = len->getType() == i32 ? len : ctx.builder.CreateSExtOrTrunc(len, i32);
        llvm::Value* refused = ctx.builder.CreateCall(ctx.getFunction("aiml_cap_set", i32, {p, i32, i32}), {c, nn, ll});
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        auto* msgBB = llvm::BasicBlock::Create(ctx.context, "capset_msg", pf);
        auto* okBB  = llvm::BasicBlock::Create(ctx.context, "capset_fine", pf);
        ctx.builder.CreateCondBr(ctx.builder.CreateICmpNE(refused, ctx.builder.getInt32(0)), msgBB, okBB);
        ctx.builder.SetInsertPoint(msgBB);
        llvm::Value* msg = ctx.builder.CreateCall(ctx.getFunction("aiml_capacity_message", p, {i32, p}), {ll, c});
        AIML::AST::aimlEmitThrowIf(ctx, ctx.builder.getTrue(), "CapacityExceededException", msg);
        ctx.builder.CreateBr(okBB);
        ctx.builder.SetInsertPoint(okBB);
    }

    llvm::Value* getElementPtr(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, llvm::Type* elemType) {
         llvm::StructType* structType = getListStructType(ctx);
         
         llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
         llvm::Value* dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
         
         return ctx.builder.CreateInBoundsGEP(elemType, dataBase, indexVal);
    }
    
    // retainFnName (spec/61 §5.4/§5.1): a shallow slice must co-own each rc-bearing element — pass
    // the element's incref (aiml_str_incref / aiml_model_incref / aiml_{list,map,buffer}_handle_incref)
    // so the fresh slice and the source share the referent with a balanced refcount (else the slice's
    // scope-drop decref/free unbalances it → leak, or double-free). nullptr = scalar (no retain).
    llvm::Value* slice(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* startVal, llvm::Value* endVal, llvm::Type* elemType, const char* retainFnName) {
        // We need struct type for allocation of the new list
        llvm::StructType* structType = getListStructType(ctx);

        // spec/61 §5 (memV3): a list<T> value is a refcounted HANDLE freed via
        // aiml_list_handle_release. slice must return a real HEAP handle — a stack alloca made the
        // receiving `sliced` local "own" stack memory, so its scope-drop released a stack pointer
        // (garbage rc header → crash in aiml_list_handle_release, test_list_slice). Mirrors str.split.
        llvm::Value* newList;
        if (ctx.memV3) {
            auto* i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Function* nw = ctx.getFunction("aiml_list_handle_new", i8p, {});
            newList = ctx.builder.CreateCall(nw, {}, "slice_handle");
        } else {
            newList = ctx.createEntryAlloca(structType, "slice_list");
        }

        // Init
        initList(ctx, newList, elemType, 4);
        
        llvm::Function* parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* headerBB = llvm::BasicBlock::Create(ctx.context, "slice_loop_head", parentFunc);
        llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(ctx.context, "slice_loop_body", parentFunc);
        llvm::BasicBlock* exitBB = llvm::BasicBlock::Create(ctx.context, "slice_loop_exit", parentFunc);
        
        llvm::Value* iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "i_slice");
        ctx.builder.CreateStore(startVal, iVar);
        
        ctx.builder.CreateBr(headerBB);
        
        // Header
        ctx.builder.SetInsertPoint(headerBB);
        llvm::Value* iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar);
        llvm::Value* cond = ctx.builder.CreateICmpSLT(iVal, endVal);
        ctx.builder.CreateCondBr(cond, bodyBB, exitBB);
        
        // Body
        ctx.builder.SetInsertPoint(bodyBB);
        llvm::Value* elem = get(ctx, listPtr, iVal, elemType);
        push(ctx, newList, elem);
        if (retainFnName) {
            // §5.4: co-own the shared element (incref) — balances the slice's per-element scope drop.
            auto* i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* elemP = (elem->getType() == i8p) ? elem
                : (elem->getType()->isPointerTy() ? ctx.builder.CreateBitCast(elem, i8p) : nullptr);
            if (elemP) {
                llvm::Function* inc = ctx.getFunction(retainFnName, ctx.builder.getVoidTy(), {i8p});
                ctx.builder.CreateCall(inc, { elemP });
            }
        }

        llvm::Value* nextI = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        ctx.builder.CreateStore(nextI, iVar);
        ctx.builder.CreateBr(headerBB);
        
        // Exit
        ctx.builder.SetInsertPoint(exitBB);
        
        return newList;
    }

    llvm::Value* getSize(CompilerContext& ctx, llvm::Value* listPtr) {
        llvm::StructType* structType = getListStructType(ctx);
        llvm::Value* sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        return ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "sizeVal");
    }

    llvm::Value* isEmpty(CompilerContext& ctx, llvm::Value* listPtr) {
        llvm::Value* size = getSize(ctx, listPtr);
        return ctx.builder.CreateICmpEQ(size, ctx.builder.getInt32(0), "isEmpty");
    }

    void clear(CompilerContext& ctx, llvm::Value* listPtr) {
        llvm::StructType* structType = getListStructType(ctx);
        llvm::Value* sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        ctx.builder.CreateStore(ctx.builder.getInt32(0), sizePtr);
    }

    void insert(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, llvm::Value* val) {
        llvm::StructType* structType = getListStructType(ctx);
        // spec/71 §5 (F71-2): one more element must fit the .capacity; nothing changes otherwise.
        checkCapacityLazy(ctx, listPtr, [&]() {
            return ctx.builder.CreateAdd(getSize(ctx, listPtr), ctx.builder.getInt32(1), "cap_next"); });
        llvm::Value* sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        llvm::Value* capPtr = ctx.builder.CreateStructGEP(structType, listPtr, 1, "capPtr");
        
        llvm::Value* sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr);
        llvm::Value* capVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), capPtr);
        
        llvm::Function* parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* growBB = llvm::BasicBlock::Create(ctx.context, "insert_grow", parentFunc);
        llvm::BasicBlock* moveBB = llvm::BasicBlock::Create(ctx.context, "insert_move", parentFunc);
        
        llvm::Value* isFull = ctx.builder.CreateICmpEQ(sizeVal, capVal);
        ctx.builder.CreateCondBr(isFull, growBB, moveBB);
        
        // Grow Block
        ctx.builder.SetInsertPoint(growBB);
        {
             llvm::Value* newCap = ctx.builder.CreateMul(capVal, ctx.builder.getInt32(2));
             ctx.builder.CreateStore(newCap, capPtr);
             
             llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
             llvm::Value* oldData = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember);
             
             llvm::Type* sz = ctx.getSizeType();
             llvm::Type* elemType = val->getType();
             llvm::Value* onePtr = ctx.builder.CreateConstInBoundsGEP1_32(elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
             llvm::Value* elemSize = ctx.builder.CreatePtrToInt(onePtr, sz);
             llvm::Value* totalNewSize = ctx.builder.CreateMul(elemSize, ctx.builder.CreateZExtOrTrunc(newCap, sz));

             llvm::Function* reallocFunc = ctx.getFunction("realloc", llvm::PointerType::get(ctx.context, 0),
                {llvm::PointerType::get(ctx.context, 0), sz});
                
             llvm::Value* newData = ctx.builder.CreateCall(reallocFunc, {oldData, totalNewSize});
             ctx.builder.CreateStore(newData, dataPtrMember);
             
             ctx.builder.CreateBr(moveBB);
        }
        
        // Move Block
        ctx.builder.SetInsertPoint(moveBB);
        
        llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
        
        llvm::Type* elemType = val->getType();
        
        llvm::Value* srcPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, indexVal);
        llvm::Value* destPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, ctx.builder.CreateAdd(indexVal, ctx.builder.getInt32(1)));
        
        llvm::Value* numToMove = ctx.builder.CreateSub(sizeVal, indexVal);
        
        // Count in bytes
        llvm::Type* sz = ctx.getSizeType();
        llvm::Value* onePtr = ctx.builder.CreateConstInBoundsGEP1_32(elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
        llvm::Value* elemSize = ctx.builder.CreatePtrToInt(onePtr, sz);
        llvm::Value* bytesToMove = ctx.builder.CreateMul(ctx.builder.CreateZExtOrTrunc(numToMove, sz), elemSize);

        llvm::Function* memmoveFunc = ctx.getFunction("memmove", llvm::PointerType::get(ctx.context, 0),
             {llvm::PointerType::get(ctx.context, 0), llvm::PointerType::get(ctx.context, 0), sz});

        // Only move if numToMove > 0
        llvm::Value* shouldMove = ctx.builder.CreateICmpSGT(numToMove, ctx.builder.getInt32(0));

        llvm::BasicBlock* doMoveBB = llvm::BasicBlock::Create(ctx.context, "do_move", parentFunc);
        llvm::BasicBlock* storeBB = llvm::BasicBlock::Create(ctx.context, "insert_store", parentFunc);
        
        ctx.builder.CreateCondBr(shouldMove, doMoveBB, storeBB);
        
        ctx.builder.SetInsertPoint(doMoveBB);
        ctx.builder.CreateCall(memmoveFunc, {destPtr, srcPtr, bytesToMove});
        ctx.builder.CreateBr(storeBB);
        
        ctx.builder.SetInsertPoint(storeBB);
        ctx.builder.CreateStore(val, srcPtr);
        
        // size++
        llvm::Value* newSize = ctx.builder.CreateAdd(sizeVal, ctx.builder.getInt32(1));
        ctx.builder.CreateStore(newSize, sizePtr);
    }

    void remove(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, llvm::Type* elemType, bool elemIsString) {
        llvm::StructType* structType = getListStructType(ctx);
        llvm::Value* sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        llvm::Value* sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr);

        llvm::Value* dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");

        llvm::Value* destPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, indexVal);
        // spec/61 §8: the list OWNS its string elements (push dups) → decref the removed element
        // before the memmove overwrites its slot, otherwise a churning capped list (event_log's
        // 40-line ring, effect/trigger logs) leaks one string per remove.
        if (elemIsString) {
            llvm::Type* i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* gone = ctx.builder.CreateLoad(i8p, destPtr, "rm_elem");
            llvm::Function* dec = ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8p});
            ctx.builder.CreateCall(dec, { gone });
        }
        llvm::Value* srcPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, ctx.builder.CreateAdd(indexVal, ctx.builder.getInt32(1)));
        
        llvm::Value* newSize = ctx.builder.CreateSub(sizeVal, ctx.builder.getInt32(1));
        llvm::Value* numToMove = ctx.builder.CreateSub(newSize, indexVal);
        
        llvm::Type* sz2 = ctx.getSizeType();
        llvm::Value* onePtr = ctx.builder.CreateConstInBoundsGEP1_32(elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
        llvm::Value* elemSize = ctx.builder.CreatePtrToInt(onePtr, sz2);
        llvm::Value* bytesToMove = ctx.builder.CreateMul(ctx.builder.CreateZExtOrTrunc(numToMove, sz2), elemSize);

        llvm::Function* memmoveFunc = ctx.getFunction("memmove", llvm::PointerType::get(ctx.context, 0),
             {llvm::PointerType::get(ctx.context, 0), llvm::PointerType::get(ctx.context, 0), sz2});

        // Only move if numToMove > 0
        llvm::Value* shouldMove = ctx.builder.CreateICmpSGT(numToMove, ctx.builder.getInt32(0));

        llvm::Function* parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* doMoveBB = llvm::BasicBlock::Create(ctx.context, "rm_do_move", parentFunc);
        llvm::BasicBlock* finishBB = llvm::BasicBlock::Create(ctx.context, "rm_finish", parentFunc);
        
        ctx.builder.CreateCondBr(shouldMove, doMoveBB, finishBB);
        
        ctx.builder.SetInsertPoint(doMoveBB);
        ctx.builder.CreateCall(memmoveFunc, {destPtr, srcPtr, bytesToMove});
        ctx.builder.CreateBr(finishBB);
        
        ctx.builder.SetInsertPoint(finishBB);
        ctx.builder.CreateStore(newSize, sizePtr);
    }

    // ── Shared IR helpers for the list-builtins (M1/M2) ─────────────────────
    namespace {
        llvm::PointerType* ptrTy(CompilerContext& ctx) {
            return llvm::PointerType::get(ctx.context, 0);
        }
        // Pointer to element slot `idx` (data + idx*sizeof(elem)).
        llvm::Value* slotPtr(CompilerContext& ctx, llvm::Value* listPtr,
                             llvm::Value* idx, llvm::Type* elemType) {
            return getElementPtr(ctx, listPtr, idx, elemType);
        }
        // Null-safe string equality (mirrors Compiler::visitStringCompare): equal
        // pointers or strcmp==0; a null on either side falls back to pointer eq.
        llvm::Value* emitStrEq(CompilerContext& ctx, llvm::Value* a, llvm::Value* b) {
            llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
            auto* nullBB  = llvm::BasicBlock::Create(ctx.context, "leq_null", pf);
            auto* cmpBB   = llvm::BasicBlock::Create(ctx.context, "leq_cmp", pf);
            auto* mergeBB = llvm::BasicBlock::Create(ctx.context, "leq_merge", pf);
            llvm::Value* ptrEq   = ctx.builder.CreateICmpEQ(a, b);
            llvm::Value* anyNull = ctx.builder.CreateOr(ctx.builder.CreateIsNull(a),
                                                        ctx.builder.CreateIsNull(b));
            ctx.builder.CreateCondBr(anyNull, nullBB, cmpBB);
            ctx.builder.SetInsertPoint(nullBB);
            llvm::BasicBlock* nullEnd = ctx.builder.GetInsertBlock();
            ctx.builder.CreateBr(mergeBB);
            ctx.builder.SetInsertPoint(cmpBB);
            llvm::Function* strcmpFn = ctx.getFunction("strcmp", ctx.builder.getInt32Ty(),
                                                       {ptrTy(ctx), ptrTy(ctx)});
            llvm::Value* r = ctx.builder.CreateCall(strcmpFn, {a, b});
            llvm::Value* strEq = ctx.builder.CreateICmpEQ(r, ctx.builder.getInt32(0));
            llvm::BasicBlock* cmpEnd = ctx.builder.GetInsertBlock();
            ctx.builder.CreateBr(mergeBB);
            ctx.builder.SetInsertPoint(mergeBB);
            llvm::PHINode* phi = ctx.builder.CreatePHI(ctx.builder.getInt1Ty(), 2, "leq");
            phi->addIncoming(ptrEq, nullEnd);
            phi->addIncoming(strEq, cmpEnd);
            return phi;
        }
        // Element equality (i1).  string → content; float → oeq; everything else
        // (int/enum/bool/ptr) → bitwise/identity eq.
        llvm::Value* emitElemEq(CompilerContext& ctx, llvm::Value* a, llvm::Value* b,
                                llvm::Type* elemType, const std::string& elemTypeName) {
            if (elemTypeName == "string") { return emitStrEq(ctx, a, b); }
            if (elemType->isFloatingPointTy()) { return ctx.builder.CreateFCmpOEQ(a, b); }
            return ctx.builder.CreateICmpEQ(a, b);
        }
        bool isUnsignedElem(const std::string& t) {
            return t == "u8" || t == "u16" || t == "u32" || t == "u64" || t == "bool";
        }
        // Null-safe "a < b" for sort.  string: null treated as "" (empty). float:
        // olt (NaN never < x → sinks toward the end under insertion sort).
        llvm::Value* emitElemLt(CompilerContext& ctx, llvm::Value* a, llvm::Value* b,
                                llvm::Type* elemType, const std::string& elemTypeName) {
            if (elemTypeName == "string") {
                llvm::Value* empty = ctx.builder.CreateGlobalString("", "lstr_empty");
                llvm::Value* aa = ctx.builder.CreateSelect(ctx.builder.CreateIsNull(a), empty, a);
                llvm::Value* bb = ctx.builder.CreateSelect(ctx.builder.CreateIsNull(b), empty, b);
                llvm::Function* strcmpFn = ctx.getFunction("strcmp", ctx.builder.getInt32Ty(),
                                                           {ptrTy(ctx), ptrTy(ctx)});
                llvm::Value* r = ctx.builder.CreateCall(strcmpFn, {aa, bb});
                return ctx.builder.CreateICmpSLT(r, ctx.builder.getInt32(0));
            }
            if (elemType->isFloatingPointTy()) { return ctx.builder.CreateFCmpOLT(a, b); }
            if (isUnsignedElem(elemTypeName)) { return ctx.builder.CreateICmpULT(a, b); }
            return ctx.builder.CreateICmpSLT(a, b);
        }
    } // anonymous namespace

    llvm::Value* indexOf(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* needle,
                         llvm::Type* elemType, const std::string& elemTypeName) {
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        llvm::Value* resVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lidx_res");
        llvm::Value* iVar   = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lidx_i");
        ctx.builder.CreateStore(ctx.builder.getInt32(-1), resVar);
        ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar);
        llvm::Value* size = getSize(ctx, listPtr);
        auto* head = llvm::BasicBlock::Create(ctx.context, "lidx_head", pf);
        auto* body = llvm::BasicBlock::Create(ctx.context, "lidx_body", pf);
        auto* hit  = llvm::BasicBlock::Create(ctx.context, "lidx_hit", pf);
        auto* next = llvm::BasicBlock::Create(ctx.context, "lidx_next", pf);
        auto* exit = llvm::BasicBlock::Create(ctx.context, "lidx_exit", pf);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(head);
        llvm::Value* iVal   = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        llvm::Value* resVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), resVar, "res");
        llvm::Value* more = ctx.builder.CreateAnd(
            ctx.builder.CreateICmpSLT(iVal, size),
            ctx.builder.CreateICmpEQ(resVal, ctx.builder.getInt32(-1)));
        ctx.builder.CreateCondBr(more, body, exit);
        ctx.builder.SetInsertPoint(body);
        llvm::Value* elem = ctx.builder.CreateLoad(elemType, slotPtr(ctx, listPtr, iVal, elemType), "elem");
        ctx.builder.CreateCondBr(emitElemEq(ctx, elem, needle, elemType, elemTypeName), hit, next);
        ctx.builder.SetInsertPoint(hit);
        ctx.builder.CreateStore(iVal, resVar);
        ctx.builder.CreateBr(next);
        ctx.builder.SetInsertPoint(next);
        ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(exit);
        return ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), resVar, "lidx_result");
    }

    llvm::Value* count(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* needle,
                       llvm::Type* elemType, const std::string& elemTypeName) {
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        llvm::Value* cntVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lcnt_c");
        llvm::Value* iVar   = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lcnt_i");
        ctx.builder.CreateStore(ctx.builder.getInt32(0), cntVar);
        ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar);
        llvm::Value* size = getSize(ctx, listPtr);
        auto* head = llvm::BasicBlock::Create(ctx.context, "lcnt_head", pf);
        auto* body = llvm::BasicBlock::Create(ctx.context, "lcnt_body", pf);
        auto* inc  = llvm::BasicBlock::Create(ctx.context, "lcnt_inc", pf);
        auto* next = llvm::BasicBlock::Create(ctx.context, "lcnt_next", pf);
        auto* exit = llvm::BasicBlock::Create(ctx.context, "lcnt_exit", pf);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(head);
        llvm::Value* iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(iVal, size), body, exit);
        ctx.builder.SetInsertPoint(body);
        llvm::Value* elem = ctx.builder.CreateLoad(elemType, slotPtr(ctx, listPtr, iVal, elemType), "elem");
        ctx.builder.CreateCondBr(emitElemEq(ctx, elem, needle, elemType, elemTypeName), inc, next);
        ctx.builder.SetInsertPoint(inc);
        llvm::Value* c = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), cntVar, "c");
        ctx.builder.CreateStore(ctx.builder.CreateAdd(c, ctx.builder.getInt32(1)), cntVar);
        ctx.builder.CreateBr(next);
        ctx.builder.SetInsertPoint(next);
        ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(exit);
        return ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), cntVar, "lcnt_result");
    }

    void extend(CompilerContext& ctx, llvm::Value* dstPtr, llvm::Value* srcPtr, llvm::Type* elemType,
                const char* retainFnName, llvm::Value* serNodes, int32_t serNodesCount) {
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        // Snapshot src length BEFORE any push: self.extend(self) must append only
        // the ORIGINAL elements, and push may realloc.  get()/push re-load the
        // data pointer each call, so a realloc mid-loop is safe.
        llvm::Value* srcLen = getSize(ctx, srcPtr);
        llvm::Value* iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lext_i");
        ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar);
        auto* head = llvm::BasicBlock::Create(ctx.context, "lext_head", pf);
        auto* body = llvm::BasicBlock::Create(ctx.context, "lext_body", pf);
        auto* exit = llvm::BasicBlock::Create(ctx.context, "lext_exit", pf);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(head);
        llvm::Value* iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(iVal, srcLen), body, exit);
        ctx.builder.SetInsertPoint(body);
        llvm::Value* elem = get(ctx, srcPtr, iVal, elemType);   // by-value copy
        // The copy is a second owner of the same referent: without this incref the appended
        // element dangles as soon as the source list is released (spec/61 §5.4).
        if (retainFnName) {
            auto* i8p = llvm::PointerType::get(ctx.context, 0);
            ctx.builder.CreateCall(ctx.getFunction(retainFnName, ctx.builder.getVoidTy(), {i8p}), { elem });
        } else if (serNodes && serNodesCount > 0) {
            auto* i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* slot = getElementPtr(ctx, srcPtr, iVal, elemType);
            ctx.builder.CreateCall(ctx.getFunction("aiml_ser_retain", ctx.builder.getVoidTy(),
                {i8p, i8p, ctx.builder.getInt32Ty()}),
                { slot, serNodes, ctx.builder.getInt32(serNodesCount) });
        }
        push(ctx, dstPtr, elem);
        ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(exit);
    }

    void reverse(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType) {
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        llvm::Value* size = getSize(ctx, listPtr);
        llvm::Value* iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lrev_i");
        llvm::Value* jVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lrev_j");
        ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar);
        ctx.builder.CreateStore(ctx.builder.CreateSub(size, ctx.builder.getInt32(1)), jVar);
        auto* head = llvm::BasicBlock::Create(ctx.context, "lrev_head", pf);
        auto* body = llvm::BasicBlock::Create(ctx.context, "lrev_body", pf);
        auto* exit = llvm::BasicBlock::Create(ctx.context, "lrev_exit", pf);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(head);
        llvm::Value* iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        llvm::Value* jVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), jVar, "j");
        ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(iVal, jVal), body, exit);
        ctx.builder.SetInsertPoint(body);
        llvm::Value* pi = slotPtr(ctx, listPtr, iVal, elemType);
        llvm::Value* pj = slotPtr(ctx, listPtr, jVal, elemType);
        llvm::Value* vi = ctx.builder.CreateLoad(elemType, pi, "vi");
        llvm::Value* vj = ctx.builder.CreateLoad(elemType, pj, "vj");
        ctx.builder.CreateStore(vj, pi);
        ctx.builder.CreateStore(vi, pj);
        ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar);
        ctx.builder.CreateStore(ctx.builder.CreateSub(jVal, ctx.builder.getInt32(1)), jVar);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(exit);
    }

    // spec/10 F10-20: a stable O(n log n) sort in the runtime (aiml_list_sort).
    void sortList(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType,
                  const std::string& elemTypeName, bool descending) {
        int kind = 0;
        if (elemTypeName == "string") { kind = AIML_SORT_STRING; }
        else if (elemType->isFloatTy()) { kind = AIML_SORT_F32; }
        else if (elemType->isDoubleTy()) { kind = AIML_SORT_F64; }
        else if (elemType->isIntegerTy()) {
            const bool isUnsigned = !elemTypeName.empty() && elemTypeName[0] == 'u';
            switch (elemType->getIntegerBitWidth()) {
                case 8:  kind = isUnsigned || elemTypeName == "bool" ? AIML_SORT_U8 : AIML_SORT_I8; break;
                case 16: kind = isUnsigned ? AIML_SORT_U16 : AIML_SORT_I16; break;
                case 32: kind = isUnsigned ? AIML_SORT_U32 : AIML_SORT_I32; break;
                case 64: kind = isUnsigned ? AIML_SORT_U64 : AIML_SORT_I64; break;
                default: break;
            }
        }
        if (!kind) { return; }
        llvm::Type* p = llvm::PointerType::get(ctx.context, 0);
        llvm::Type* i32 = ctx.builder.getInt32Ty();
        ctx.builder.CreateCall(ctx.getFunction("aiml_list_sort", ctx.builder.getVoidTy(), {p, i32, i32}),
                               {listPtr, ctx.builder.getInt32(kind), ctx.builder.getInt32(descending ? 1 : 0)});
    }

    void shuffle(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType) {
        llvm::Function* pf = ctx.builder.GetInsertBlock()->getParent();
        llvm::Value* size = getSize(ctx, listPtr);
        llvm::Function* rndFn = ctx.getFunction("aiml_math_random_int", ctx.builder.getInt32Ty(),
                                                {ctx.builder.getInt32Ty(), ctx.builder.getInt32Ty()});
        llvm::Value* iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lshf_i");
        // Fisher-Yates: for i = size-1; i >= 1; i-- : j = rand[0,i]; swap(i,j)
        ctx.builder.CreateStore(ctx.builder.CreateSub(size, ctx.builder.getInt32(1)), iVar);
        auto* head = llvm::BasicBlock::Create(ctx.context, "lshf_head", pf);
        auto* body = llvm::BasicBlock::Create(ctx.context, "lshf_body", pf);
        auto* exit = llvm::BasicBlock::Create(ctx.context, "lshf_exit", pf);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(head);
        llvm::Value* iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        ctx.builder.CreateCondBr(ctx.builder.CreateICmpSGE(iVal, ctx.builder.getInt32(1)), body, exit);
        ctx.builder.SetInsertPoint(body);
        // j = random_int(0, i+1)  → inclusive [0, i]
        llvm::Value* hi = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        llvm::Value* jVal = ctx.builder.CreateCall(rndFn, {ctx.builder.getInt32(0), hi}, "j");
        llvm::Value* pi = slotPtr(ctx, listPtr, iVal, elemType);
        llvm::Value* pj = slotPtr(ctx, listPtr, jVal, elemType);
        llvm::Value* vi = ctx.builder.CreateLoad(elemType, pi, "vi");
        llvm::Value* vj = ctx.builder.CreateLoad(elemType, pj, "vj");
        ctx.builder.CreateStore(vj, pi);
        ctx.builder.CreateStore(vi, pj);
        ctx.builder.CreateStore(ctx.builder.CreateSub(iVal, ctx.builder.getInt32(1)), iVar);
        ctx.builder.CreateBr(head);
        ctx.builder.SetInsertPoint(exit);
    }


}
