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
        if (t == nullptr) {
            t = llvm::StructType::create(ctx.context, {
                ctx.builder.getInt32Ty(), // size
                ctx.builder.getInt32Ty(), // capacity
                llvm::PointerType::get(ctx.context, 0) // data (opaque ptr)
            }, "GenericList");
        }
        return t;
    }

    void initList(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType, int32_t initialCapacity) {
        llvm::Type* const sz  = ctx.getSizeType();
        llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);

        llvm::StructType* const structType = getListStructType(ctx);

        // 1. Set Size = 0
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), sizePtr));

        // 2. Set Capacity = initialCapacity
        llvm::Value* const capPtr = ctx.builder.CreateStructGEP(structType, listPtr, 1, "capPtr");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(initialCapacity), capPtr));

        // 3. Malloc Data. All size arithmetic uses size_t (i64 on x86_64,
        // i32 on wasm32) so the malloc call signature matches. The
        // earlier hardcoded i64 silently produced an `unreachable` stub
        // on wasm32 because the malloc arg type didn't match the
        // declaration. Same class of bug as the 2026-05-15 memcpy fix.
        llvm::Value* const onePtr = ctx.builder.CreateConstInBoundsGEP1_32(
            elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
        llvm::Value* const elemSize = ctx.builder.CreatePtrToInt(onePtr, sz);

        llvm::Value* const sizeVal = ctx.builder.getInt32(initialCapacity);
        llvm::Value* const totalSize = ctx.builder.CreateMul(
            elemSize, ctx.builder.CreateZExtOrTrunc(sizeVal, sz));

        llvm::Function* const mallocFunc = ctx.getFunction("malloc", ptrTy, {sz});
        llvm::Value* const dataVoidPtr = ctx.builder.CreateCall(mallocFunc, {totalSize});

        llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        static_cast<void>(ctx.builder.CreateStore(dataVoidPtr, dataPtrMember));
    }
    
    void push(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* val) {
        llvm::StructType* const structType = getListStructType(ctx);
        // spec/71 §5 (F71-2): one more element must fit the .capacity; nothing changes otherwise.
        checkCapacityLazy(ctx, listPtr, [&]() {
            return ctx.builder.CreateAdd(getSize(ctx, listPtr), ctx.builder.getInt32(1), "cap_next"); });
        
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        llvm::Value* const capPtr = ctx.builder.CreateStructGEP(structType, listPtr, 1, "capPtr");
        
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "size");
        llvm::Value* const capVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), capPtr, "capacity");
        
        // Check if Size == Capacity
        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const growBB = llvm::BasicBlock::Create(ctx.context, "grow", parentFunc);
        llvm::BasicBlock* const contBB = llvm::BasicBlock::Create(ctx.context, "cont", parentFunc);
        
        llvm::Value* const isFull = ctx.builder.CreateICmpEQ(sizeVal, capVal);
        static_cast<void>(ctx.builder.CreateCondBr(isFull, growBB, contBB));
        
        // Grow Block
        ctx.builder.SetInsertPoint(growBB);
        {
            llvm::Value* const doubled = ctx.builder.CreateMul(capVal, ctx.builder.getInt32(2));
            llvm::Value* const minCap = ctx.builder.getInt32(4);
            llvm::Value* const newCap = ctx.builder.CreateSelect(
                ctx.builder.CreateICmpSGT(doubled, ctx.builder.getInt32(0)), doubled, minCap);
            static_cast<void>(ctx.builder.CreateStore(newCap, capPtr));
            
            llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
            llvm::Value* const oldData = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember);
            
            llvm::Type* const sz = ctx.getSizeType();
            llvm::Type* const elemType = val->getType();
            llvm::Value* const onePtr = ctx.builder.CreateConstInBoundsGEP1_32(elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
            llvm::Value* const elemSize = ctx.builder.CreatePtrToInt(onePtr, sz);
            llvm::Value* const totalNewSize = ctx.builder.CreateMul(elemSize, ctx.builder.CreateZExtOrTrunc(newCap, sz));

            llvm::Function* const reallocFunc = ctx.getFunction("realloc", llvm::PointerType::get(ctx.context, 0),
                {llvm::PointerType::get(ctx.context, 0), sz});

            llvm::Value* const newData = ctx.builder.CreateCall(reallocFunc, {oldData, totalNewSize});
            static_cast<void>(ctx.builder.CreateStore(newData, dataPtrMember));
            
            static_cast<void>(ctx.builder.CreateBr(contBB));
        }
        
        // Continue Block
        ctx.builder.SetInsertPoint(contBB);
        
        llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* const dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
        
        llvm::Value* const destPtr = ctx.builder.CreateInBoundsGEP(val->getType(), dataBase, sizeVal);
        static_cast<void>(ctx.builder.CreateStore(val, destPtr));
        
        llvm::Value* const newSize = ctx.builder.CreateAdd(sizeVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(newSize, sizePtr));
    }

    void pushDeepCopyModel(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* srcAddr,
                           llvm::Type* elemType, llvm::Value* serNodes, int32_t serCount) {
        // Append a zero-initialised slot (reuse push's grow/append), then deep-copy the source
        // model into it. The zeroed slot satisfies aiml_ser_deep_copy's "dst all-NULL" precondition.
        push(ctx, listPtr, llvm::Constant::getNullValue(elemType));
        llvm::StructType* const st = getListStructType(ctx);
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(st, listPtr, 0, "sizePtr");
        llvm::Value* const sizeNow = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "size");
        llvm::Value* const idx = ctx.builder.CreateSub(sizeNow, ctx.builder.getInt32(1), "lastIdx");
        llvm::Value* const slot = getElementPtr(ctx, listPtr, idx, elemType);
        llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
        llvm::Function* const dc = ctx.getFunction("aiml_ser_deep_copy", ctx.builder.getVoidTy(),
            {p, p, p, ctx.builder.getInt32Ty()});
        static_cast<void>(ctx.builder.CreateCall(dc, { slot, srcAddr, serNodes, ctx.builder.getInt32(serCount) }));
    }

    llvm::Value* pop(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType) {
        llvm::StructType* const structType = getListStructType(ctx);

        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "size");
        
        llvm::Value* const newSize = ctx.builder.CreateSub(sizeVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(newSize, sizePtr));
        
        llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* const dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
        
        llvm::Value* const slotPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, newSize);
        return ctx.builder.CreateLoad(elemType, slotPtr, "poppedVal");
    }

    llvm::Value* get(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, llvm::Type* elemType) {
        llvm::StructType* const structType = getListStructType(ctx);
        
        llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* const dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
        
        llvm::Value* const slotPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, indexVal);
        return ctx.builder.CreateLoad(elemType, slotPtr, "getVal");
    }

    void checkIndex(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, bool allowEnd) {
        checkBounds(ctx, indexVal, getSize(ctx, listPtr), allowEnd);
    }

    void checkBounds(CompilerContext& ctx, llvm::Value* indexVal, llvm::Value* len, bool allowEnd) {
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        llvm::Value* const idx = indexVal->getType() == i32 ? indexVal : ctx.builder.CreateSExtOrTrunc(indexVal, i32);
        llvm::Value* const size = len->getType() == i32 ? len : ctx.builder.CreateSExtOrTrunc(len, i32);
        llvm::Value* const below = ctx.builder.CreateICmpSLT(idx, ctx.builder.getInt32(0), "idx_neg");
        llvm::Value* const above = allowEnd ? ctx.builder.CreateICmpSGT(idx, size, "idx_past")
                                      : ctx.builder.CreateICmpSGE(idx, size, "idx_past");
        llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* const bad = ctx.builder.CreateOr(below, above, "idx_bad");
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        auto* const msgBB = llvm::BasicBlock::Create(ctx.context, "idx_msg", pf);
        auto* const okBB  = llvm::BasicBlock::Create(ctx.context, "idx_fine", pf);
        static_cast<void>(ctx.builder.CreateCondBr(bad, msgBB, okBB));
        ctx.builder.SetInsertPoint(msgBB);       // the message is built only on the failing path
        llvm::Value* const msg = ctx.builder.CreateCall(ctx.getFunction("aiml_index_message", p, {i32, i32}), {idx, size});
        AIML::AST::aimlEmitThrowIf(ctx, ctx.builder.getTrue(), "IndexOutOfBoundsException", msg);
        static_cast<void>(ctx.builder.CreateBr(okBB));
        ctx.builder.SetInsertPoint(okBB);
    }

    static llvm::Value* capActive(CompilerContext& ctx) {
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        llvm::GlobalVariable* g = ctx.module().getNamedGlobal("aiml_cap_active");
        if (g == nullptr) { g = new llvm::GlobalVariable(ctx.module(), i32, false,
                                             llvm::GlobalValue::ExternalLinkage, nullptr, "aiml_cap_active"); }
        return ctx.builder.CreateLoad(i32, g, "cap_active");
    }

    // A compiler-synthesized helper (__aiml_deser_*, __aiml_ser_*, …) is emitted while a user
    // function is being compiled: a throw there would unwind with THAT function's cleanups (IR
    // that does not verify).  Helpers only fill containers they created themselves — never one
    // with a capacity — so they skip the check.
    static bool inSynthesizedHelper(CompilerContext& ctx) {
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        return pf->hasInternalLinkage() && pf->getName().starts_with("__aiml_");
    }

    void checkCapacityLazy(CompilerContext& ctx, llvm::Value* container,
                           const std::function<llvm::Value*()>& newLen) {
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
        if (inSynthesizedHelper(ctx)) { return; }
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        auto* const askBB = llvm::BasicBlock::Create(ctx.context, "cap_ask", pf);
        auto* const msgBB = llvm::BasicBlock::Create(ctx.context, "cap_msg", pf);
        auto* const okBB  = llvm::BasicBlock::Create(ctx.context, "cap_fine", pf);
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpNE(capActive(ctx), ctx.builder.getInt32(0)), askBB, okBB));
        ctx.builder.SetInsertPoint(askBB);
        llvm::Value* const c = ctx.builder.CreateBitCast(container, p);
        llvm::Value* n = newLen();
        if (n->getType() != i32) { n = ctx.builder.CreateSExtOrTrunc(n, i32); }
        llvm::Value* const over = ctx.builder.CreateCall(ctx.getFunction("aiml_cap_exceeds", i32, {p, i32}), {c, n});
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpNE(over, ctx.builder.getInt32(0)), msgBB, okBB));
        ctx.builder.SetInsertPoint(msgBB);
        llvm::Value* const msg = ctx.builder.CreateCall(ctx.getFunction("aiml_capacity_message", p, {i32, p}), {n, c});
        AIML::AST::aimlEmitThrowIf(ctx, ctx.builder.getTrue(), "CapacityExceededException", msg);
        static_cast<void>(ctx.builder.CreateBr(okBB));
        ctx.builder.SetInsertPoint(okBB);
    }

    void checkCapacity(CompilerContext& ctx, llvm::Value* container, llvm::Value* newLen) {
        checkCapacityLazy(ctx, container, [newLen]() { return newLen; });
    }

    llvm::Value* getCapacity(CompilerContext& ctx, llvm::Value* container) {
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
        return ctx.builder.CreateCall(ctx.getFunction("aiml_cap_get", i32, {p}),
                                      {ctx.builder.CreateBitCast(container, p)}, "capacity");
    }

    void setCapacity(CompilerContext& ctx, llvm::Value* container, llvm::Value* n, llvm::Value* len) {
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* const c = ctx.builder.CreateBitCast(container, p);
        llvm::Value* const nn = n->getType() == i32 ? n : ctx.builder.CreateSExtOrTrunc(n, i32);
        llvm::Value* const ll = len->getType() == i32 ? len : ctx.builder.CreateSExtOrTrunc(len, i32);
        llvm::Value* const refused = ctx.builder.CreateCall(ctx.getFunction("aiml_cap_set", i32, {p, i32, i32}), {c, nn, ll});
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        auto* const msgBB = llvm::BasicBlock::Create(ctx.context, "capset_msg", pf);
        auto* const okBB  = llvm::BasicBlock::Create(ctx.context, "capset_fine", pf);
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpNE(refused, ctx.builder.getInt32(0)), msgBB, okBB));
        ctx.builder.SetInsertPoint(msgBB);
        llvm::Value* const msg = ctx.builder.CreateCall(ctx.getFunction("aiml_capacity_message", p, {i32, p}), {ll, c});
        AIML::AST::aimlEmitThrowIf(ctx, ctx.builder.getTrue(), "CapacityExceededException", msg);
        static_cast<void>(ctx.builder.CreateBr(okBB));
        ctx.builder.SetInsertPoint(okBB);
    }

    llvm::Value* getElementPtr(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, llvm::Type* elemType) {
         llvm::StructType* const structType = getListStructType(ctx);
         
         llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
         llvm::Value* const dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
         
         return ctx.builder.CreateInBoundsGEP(elemType, dataBase, indexVal);
    }
    
    // retainFnName (spec/61 §5.4/§5.1): a shallow slice must co-own each rc-bearing element — pass
    // the element's incref (aiml_str_incref / aiml_model_incref / aiml_{list,map,buffer}_handle_incref)
    // so the fresh slice and the source share the referent with a balanced refcount (else the slice's
    // scope-drop decref/free unbalances it → leak, or double-free). nullptr = scalar (no retain).
    llvm::Value* slice(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* startVal, llvm::Value* endVal, llvm::Type* elemType, const char* retainFnName) {
        // We need struct type for allocation of the new list
        llvm::StructType* const structType = getListStructType(ctx);

        // spec/61 §5 (memV3): a list<T> value is a refcounted HANDLE freed via
        // aiml_list_handle_release. slice must return a real HEAP handle — a stack alloca made the
        // receiving `sliced` local "own" stack memory, so its scope-drop released a stack pointer
        // (garbage rc header → crash in aiml_list_handle_release, test_list_slice). Mirrors str.split.
        llvm::Value* newList = nullptr;
        if (ctx.memV3) {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Function* const nw = ctx.getFunction("aiml_list_handle_new", i8p, {});
            newList = ctx.builder.CreateCall(nw, {}, "slice_handle");
        } else {
            newList = ctx.createEntryAlloca(structType, "slice_list");
        }

        // Init
        initList(ctx, newList, elemType, 4);
        
        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const headerBB = llvm::BasicBlock::Create(ctx.context, "slice_loop_head", parentFunc);
        llvm::BasicBlock* const bodyBB = llvm::BasicBlock::Create(ctx.context, "slice_loop_body", parentFunc);
        llvm::BasicBlock* const exitBB = llvm::BasicBlock::Create(ctx.context, "slice_loop_exit", parentFunc);
        
        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "i_slice");
        static_cast<void>(ctx.builder.CreateStore(startVal, iVar));
        
        static_cast<void>(ctx.builder.CreateBr(headerBB));
        
        // Header
        ctx.builder.SetInsertPoint(headerBB);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar);
        llvm::Value* const cond = ctx.builder.CreateICmpSLT(iVal, endVal);
        static_cast<void>(ctx.builder.CreateCondBr(cond, bodyBB, exitBB));
        
        // Body
        ctx.builder.SetInsertPoint(bodyBB);
        llvm::Value* const elem = get(ctx, listPtr, iVal, elemType);
        push(ctx, newList, elem);
        if (retainFnName != nullptr) {
            // §5.4: co-own the shared element (incref) — balances the slice's per-element scope drop.
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* const elemP = (elem->getType() == i8p) ? elem
                : (elem->getType()->isPointerTy() ? ctx.builder.CreateBitCast(elem, i8p) : nullptr);
            if (elemP != nullptr) {
                llvm::Function* const inc = ctx.getFunction(retainFnName, ctx.builder.getVoidTy(), {i8p});
                static_cast<void>(ctx.builder.CreateCall(inc, { elemP }));
            }
        }

        llvm::Value* const nextI = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(nextI, iVar));
        static_cast<void>(ctx.builder.CreateBr(headerBB));
        
        // Exit
        ctx.builder.SetInsertPoint(exitBB);
        
        return newList;
    }

    llvm::Value* getSize(CompilerContext& ctx, llvm::Value* listPtr) {
        llvm::StructType* const structType = getListStructType(ctx);
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        return ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "sizeVal");
    }

    llvm::Value* isEmpty(CompilerContext& ctx, llvm::Value* listPtr) {
        llvm::Value* const size = getSize(ctx, listPtr);
        return ctx.builder.CreateICmpEQ(size, ctx.builder.getInt32(0), "isEmpty");
    }

    void clear(CompilerContext& ctx, llvm::Value* listPtr) {
        llvm::StructType* const structType = getListStructType(ctx);
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), sizePtr));
    }

    void insert(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, llvm::Value* val) {
        llvm::StructType* const structType = getListStructType(ctx);
        // spec/71 §5 (F71-2): one more element must fit the .capacity; nothing changes otherwise.
        checkCapacityLazy(ctx, listPtr, [&]() {
            return ctx.builder.CreateAdd(getSize(ctx, listPtr), ctx.builder.getInt32(1), "cap_next"); });
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        llvm::Value* const capPtr = ctx.builder.CreateStructGEP(structType, listPtr, 1, "capPtr");
        
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr);
        llvm::Value* const capVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), capPtr);
        
        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const growBB = llvm::BasicBlock::Create(ctx.context, "insert_grow", parentFunc);
        llvm::BasicBlock* const moveBB = llvm::BasicBlock::Create(ctx.context, "insert_move", parentFunc);
        
        llvm::Value* const isFull = ctx.builder.CreateICmpEQ(sizeVal, capVal);
        static_cast<void>(ctx.builder.CreateCondBr(isFull, growBB, moveBB));
        
        // Grow Block
        ctx.builder.SetInsertPoint(growBB);
        {
             llvm::Value* const newCap = ctx.builder.CreateMul(capVal, ctx.builder.getInt32(2));
             static_cast<void>(ctx.builder.CreateStore(newCap, capPtr));
             
             llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
             llvm::Value* const oldData = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember);
             
             llvm::Type* const sz = ctx.getSizeType();
             llvm::Type* const elemType = val->getType();
             llvm::Value* const onePtr = ctx.builder.CreateConstInBoundsGEP1_32(elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
             llvm::Value* const elemSize = ctx.builder.CreatePtrToInt(onePtr, sz);
             llvm::Value* const totalNewSize = ctx.builder.CreateMul(elemSize, ctx.builder.CreateZExtOrTrunc(newCap, sz));

             llvm::Function* const reallocFunc = ctx.getFunction("realloc", llvm::PointerType::get(ctx.context, 0),
                {llvm::PointerType::get(ctx.context, 0), sz});
                
             llvm::Value* const newData = ctx.builder.CreateCall(reallocFunc, {oldData, totalNewSize});
             static_cast<void>(ctx.builder.CreateStore(newData, dataPtrMember));
             
             static_cast<void>(ctx.builder.CreateBr(moveBB));
        }
        
        // Move Block
        ctx.builder.SetInsertPoint(moveBB);
        
        llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* const dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");
        
        llvm::Type* const elemType = val->getType();
        
        llvm::Value* const srcPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, indexVal);
        llvm::Value* const destPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, ctx.builder.CreateAdd(indexVal, ctx.builder.getInt32(1)));
        
        llvm::Value* const numToMove = ctx.builder.CreateSub(sizeVal, indexVal);
        
        // Count in bytes
        llvm::Type* const sz = ctx.getSizeType();
        llvm::Value* const onePtr = ctx.builder.CreateConstInBoundsGEP1_32(elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
        llvm::Value* const elemSize = ctx.builder.CreatePtrToInt(onePtr, sz);
        llvm::Value* const bytesToMove = ctx.builder.CreateMul(ctx.builder.CreateZExtOrTrunc(numToMove, sz), elemSize);

        llvm::Function* const memmoveFunc = ctx.getFunction("memmove", llvm::PointerType::get(ctx.context, 0),
             {llvm::PointerType::get(ctx.context, 0), llvm::PointerType::get(ctx.context, 0), sz});

        // Only move if numToMove > 0
        llvm::Value* const shouldMove = ctx.builder.CreateICmpSGT(numToMove, ctx.builder.getInt32(0));

        llvm::BasicBlock* const doMoveBB = llvm::BasicBlock::Create(ctx.context, "do_move", parentFunc);
        llvm::BasicBlock* const storeBB = llvm::BasicBlock::Create(ctx.context, "insert_store", parentFunc);
        
        static_cast<void>(ctx.builder.CreateCondBr(shouldMove, doMoveBB, storeBB));
        
        ctx.builder.SetInsertPoint(doMoveBB);
        static_cast<void>(ctx.builder.CreateCall(memmoveFunc, {destPtr, srcPtr, bytesToMove}));
        static_cast<void>(ctx.builder.CreateBr(storeBB));
        
        ctx.builder.SetInsertPoint(storeBB);
        static_cast<void>(ctx.builder.CreateStore(val, srcPtr));
        
        // size++
        llvm::Value* const newSize = ctx.builder.CreateAdd(sizeVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(newSize, sizePtr));
    }

    void remove(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* indexVal, llvm::Type* elemType, bool elemIsString) {
        llvm::StructType* const structType = getListStructType(ctx);
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(structType, listPtr, 0, "sizePtr");
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr);

        llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, listPtr, 2, "dataPtr");
        llvm::Value* const dataBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), dataPtrMember, "dataBase");

        llvm::Value* const destPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, indexVal);
        // spec/61 §8: the list OWNS its string elements (push dups) → decref the removed element
        // before the memmove overwrites its slot, otherwise a churning capped list (event_log's
        // 40-line ring, effect/trigger logs) leaks one string per remove.
        if (elemIsString) {
            llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* const gone = ctx.builder.CreateLoad(i8p, destPtr, "rm_elem");
            llvm::Function* const dec = ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(dec, { gone }));
        }
        llvm::Value* const srcPtr = ctx.builder.CreateInBoundsGEP(elemType, dataBase, ctx.builder.CreateAdd(indexVal, ctx.builder.getInt32(1)));
        
        llvm::Value* const newSize = ctx.builder.CreateSub(sizeVal, ctx.builder.getInt32(1));
        llvm::Value* const numToMove = ctx.builder.CreateSub(newSize, indexVal);
        
        llvm::Type* const sz2 = ctx.getSizeType();
        llvm::Value* const onePtr = ctx.builder.CreateConstInBoundsGEP1_32(elemType, llvm::Constant::getNullValue(elemType->getPointerTo()), 1);
        llvm::Value* const elemSize = ctx.builder.CreatePtrToInt(onePtr, sz2);
        llvm::Value* const bytesToMove = ctx.builder.CreateMul(ctx.builder.CreateZExtOrTrunc(numToMove, sz2), elemSize);

        llvm::Function* const memmoveFunc = ctx.getFunction("memmove", llvm::PointerType::get(ctx.context, 0),
             {llvm::PointerType::get(ctx.context, 0), llvm::PointerType::get(ctx.context, 0), sz2});

        // Only move if numToMove > 0
        llvm::Value* const shouldMove = ctx.builder.CreateICmpSGT(numToMove, ctx.builder.getInt32(0));

        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const doMoveBB = llvm::BasicBlock::Create(ctx.context, "rm_do_move", parentFunc);
        llvm::BasicBlock* const finishBB = llvm::BasicBlock::Create(ctx.context, "rm_finish", parentFunc);
        
        static_cast<void>(ctx.builder.CreateCondBr(shouldMove, doMoveBB, finishBB));
        
        ctx.builder.SetInsertPoint(doMoveBB);
        static_cast<void>(ctx.builder.CreateCall(memmoveFunc, {destPtr, srcPtr, bytesToMove}));
        static_cast<void>(ctx.builder.CreateBr(finishBB));
        
        ctx.builder.SetInsertPoint(finishBB);
        static_cast<void>(ctx.builder.CreateStore(newSize, sizePtr));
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
            llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
            auto* const nullBB  = llvm::BasicBlock::Create(ctx.context, "leq_null", pf);
            auto* const cmpBB   = llvm::BasicBlock::Create(ctx.context, "leq_cmp", pf);
            auto* const mergeBB = llvm::BasicBlock::Create(ctx.context, "leq_merge", pf);
            llvm::Value* const ptrEq   = ctx.builder.CreateICmpEQ(a, b);
            llvm::Value* const anyNull = ctx.builder.CreateOr(ctx.builder.CreateIsNull(a),
                                                        ctx.builder.CreateIsNull(b));
            static_cast<void>(ctx.builder.CreateCondBr(anyNull, nullBB, cmpBB));
            ctx.builder.SetInsertPoint(nullBB);
            llvm::BasicBlock* const nullEnd = ctx.builder.GetInsertBlock();
            static_cast<void>(ctx.builder.CreateBr(mergeBB));
            ctx.builder.SetInsertPoint(cmpBB);
            llvm::Function* const strcmpFn = ctx.getFunction("strcmp", ctx.builder.getInt32Ty(),
                                                       {ptrTy(ctx), ptrTy(ctx)});
            llvm::Value* const r = ctx.builder.CreateCall(strcmpFn, {a, b});
            llvm::Value* const strEq = ctx.builder.CreateICmpEQ(r, ctx.builder.getInt32(0));
            llvm::BasicBlock* const cmpEnd = ctx.builder.GetInsertBlock();
            static_cast<void>(ctx.builder.CreateBr(mergeBB));
            ctx.builder.SetInsertPoint(mergeBB);
            llvm::PHINode* phi = ctx.builder.CreatePHI(ctx.builder.getInt1Ty(), 2, "leq");
            phi->addIncoming(ptrEq, nullEnd);
            phi->addIncoming(strEq, cmpEnd);
            return phi;
        }
        // Element equality (i1).  string → content; float → oeq; everything else
        // (int/enum/bool/ptr) → bitwise/identity eq.
        llvm::Value* emitElemEq(CompilerContext& ctx, llvm::Value* a, llvm::Value* b,
                                const llvm::Type* elemType, const std::string& elemTypeName) {
            if (elemTypeName == "string") { return emitStrEq(ctx, a, b); }
            if (elemType->isFloatingPointTy()) { return ctx.builder.CreateFCmpOEQ(a, b); }
            return ctx.builder.CreateICmpEQ(a, b);
        }
    } // anonymous namespace

    llvm::Value* indexOf(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* needle,
                         llvm::Type* elemType, const std::string& elemTypeName) {
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        llvm::Value* const resVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lidx_res");
        llvm::Value* const iVar   = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lidx_i");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(-1), resVar));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));
        llvm::Value* const size = getSize(ctx, listPtr);
        auto* const head = llvm::BasicBlock::Create(ctx.context, "lidx_head", pf);
        auto* const body = llvm::BasicBlock::Create(ctx.context, "lidx_body", pf);
        auto* const hit  = llvm::BasicBlock::Create(ctx.context, "lidx_hit", pf);
        auto* const next = llvm::BasicBlock::Create(ctx.context, "lidx_next", pf);
        auto* const exit = llvm::BasicBlock::Create(ctx.context, "lidx_exit", pf);
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(head);
        llvm::Value* const iVal   = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        llvm::Value* const resVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), resVar, "res");
        llvm::Value* const more = ctx.builder.CreateAnd(
            ctx.builder.CreateICmpSLT(iVal, size),
            ctx.builder.CreateICmpEQ(resVal, ctx.builder.getInt32(-1)));
        static_cast<void>(ctx.builder.CreateCondBr(more, body, exit));
        ctx.builder.SetInsertPoint(body);
        llvm::Value* const elem = ctx.builder.CreateLoad(elemType, slotPtr(ctx, listPtr, iVal, elemType), "elem");
        static_cast<void>(ctx.builder.CreateCondBr(emitElemEq(ctx, elem, needle, elemType, elemTypeName), hit, next));
        ctx.builder.SetInsertPoint(hit);
        static_cast<void>(ctx.builder.CreateStore(iVal, resVar));
        static_cast<void>(ctx.builder.CreateBr(next));
        ctx.builder.SetInsertPoint(next);
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar));
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(exit);
        return ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), resVar, "lidx_result");
    }

    llvm::Value* count(CompilerContext& ctx, llvm::Value* listPtr, llvm::Value* needle,
                       llvm::Type* elemType, const std::string& elemTypeName) {
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        llvm::Value* const cntVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lcnt_c");
        llvm::Value* const iVar   = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lcnt_i");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), cntVar));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));
        llvm::Value* const size = getSize(ctx, listPtr);
        auto* const head = llvm::BasicBlock::Create(ctx.context, "lcnt_head", pf);
        auto* const body = llvm::BasicBlock::Create(ctx.context, "lcnt_body", pf);
        auto* const inc  = llvm::BasicBlock::Create(ctx.context, "lcnt_inc", pf);
        auto* const next = llvm::BasicBlock::Create(ctx.context, "lcnt_next", pf);
        auto* const exit = llvm::BasicBlock::Create(ctx.context, "lcnt_exit", pf);
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(head);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(iVal, size), body, exit));
        ctx.builder.SetInsertPoint(body);
        llvm::Value* const elem = ctx.builder.CreateLoad(elemType, slotPtr(ctx, listPtr, iVal, elemType), "elem");
        static_cast<void>(ctx.builder.CreateCondBr(emitElemEq(ctx, elem, needle, elemType, elemTypeName), inc, next));
        ctx.builder.SetInsertPoint(inc);
        llvm::Value* const c = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), cntVar, "c");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateAdd(c, ctx.builder.getInt32(1)), cntVar));
        static_cast<void>(ctx.builder.CreateBr(next));
        ctx.builder.SetInsertPoint(next);
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar));
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(exit);
        return ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), cntVar, "lcnt_result");
    }

    void extend(CompilerContext& ctx, llvm::Value* dstPtr, llvm::Value* srcPtr, llvm::Type* elemType,
                const char* retainFnName, llvm::Value* serNodes, int32_t serNodesCount) {
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        // Snapshot src length BEFORE any push: self.extend(self) must append only
        // the ORIGINAL elements, and push may realloc.  get()/push re-load the
        // data pointer each call, so a realloc mid-loop is safe.
        llvm::Value* const srcLen = getSize(ctx, srcPtr);
        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lext_i");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));
        auto* const head = llvm::BasicBlock::Create(ctx.context, "lext_head", pf);
        auto* const body = llvm::BasicBlock::Create(ctx.context, "lext_body", pf);
        auto* const exit = llvm::BasicBlock::Create(ctx.context, "lext_exit", pf);
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(head);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(iVal, srcLen), body, exit));
        ctx.builder.SetInsertPoint(body);
        llvm::Value* const elem = get(ctx, srcPtr, iVal, elemType);   // by-value copy
        // The copy is a second owner of the same referent: without this incref the appended
        // element dangles as soon as the source list is released (spec/61 §5.4).
        if (retainFnName != nullptr) {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(retainFnName, ctx.builder.getVoidTy(), {i8p}), { elem }));
        } else if (serNodes != nullptr && serNodesCount > 0) {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* const slot = getElementPtr(ctx, srcPtr, iVal, elemType);
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_retain", ctx.builder.getVoidTy(),
                {i8p, i8p, ctx.builder.getInt32Ty()}),
                { slot, serNodes, ctx.builder.getInt32(serNodesCount) }));
        } else {
            // No other case.
        }
        push(ctx, dstPtr, elem);
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar));
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(exit);
    }

    void reverse(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType) {
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        llvm::Value* const size = getSize(ctx, listPtr);
        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lrev_i");
        llvm::Value* const jVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lrev_j");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateSub(size, ctx.builder.getInt32(1)), jVar));
        auto* const head = llvm::BasicBlock::Create(ctx.context, "lrev_head", pf);
        auto* const body = llvm::BasicBlock::Create(ctx.context, "lrev_body", pf);
        auto* const exit = llvm::BasicBlock::Create(ctx.context, "lrev_exit", pf);
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(head);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        llvm::Value* const jVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), jVar, "j");
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(iVal, jVal), body, exit));
        ctx.builder.SetInsertPoint(body);
        llvm::Value* const pi = slotPtr(ctx, listPtr, iVal, elemType);
        llvm::Value* const pj = slotPtr(ctx, listPtr, jVal, elemType);
        llvm::Value* const vi = ctx.builder.CreateLoad(elemType, pi, "vi");
        llvm::Value* const vj = ctx.builder.CreateLoad(elemType, pj, "vj");
        static_cast<void>(ctx.builder.CreateStore(vj, pi));
        static_cast<void>(ctx.builder.CreateStore(vi, pj));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateSub(jVal, ctx.builder.getInt32(1)), jVar));
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(exit);
    }

    // spec/10 F10-20: a stable O(n log n) sort in the runtime (aiml_list_sort).
    void sortList(CompilerContext& ctx, llvm::Value* listPtr, const llvm::Type* elemType,
                  const std::string& elemTypeName, bool descending) {
        int32_t kind = 0;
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
        } else {
            // No other case.
        }
        if (kind == 0) { return; }
        llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_list_sort", ctx.builder.getVoidTy(), {p, i32, i32}),
                               {listPtr, ctx.builder.getInt32(kind), ctx.builder.getInt32(descending ? 1 : 0)}));
    }

    void shuffle(CompilerContext& ctx, llvm::Value* listPtr, llvm::Type* elemType) {
        llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
        llvm::Value* const size = getSize(ctx, listPtr);
        llvm::Function* const rndFn = ctx.getFunction("aiml_math_random_int", ctx.builder.getInt32Ty(),
                                                {ctx.builder.getInt32Ty(), ctx.builder.getInt32Ty()});
        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lshf_i");
        // Fisher-Yates: for i = size-1; i >= 1; i-- : j = rand[0,i]; swap(i,j)
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateSub(size, ctx.builder.getInt32(1)), iVar));
        auto* const head = llvm::BasicBlock::Create(ctx.context, "lshf_head", pf);
        auto* const body = llvm::BasicBlock::Create(ctx.context, "lshf_body", pf);
        auto* const exit = llvm::BasicBlock::Create(ctx.context, "lshf_exit", pf);
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(head);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar, "i");
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSGE(iVal, ctx.builder.getInt32(1)), body, exit));
        ctx.builder.SetInsertPoint(body);
        // j = random_int(0, i+1)  → inclusive [0, i]
        llvm::Value* const hi = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        llvm::Value* const jVal = ctx.builder.CreateCall(rndFn, {ctx.builder.getInt32(0), hi}, "j");
        llvm::Value* const pi = slotPtr(ctx, listPtr, iVal, elemType);
        llvm::Value* const pj = slotPtr(ctx, listPtr, jVal, elemType);
        llvm::Value* const vi = ctx.builder.CreateLoad(elemType, pi, "vi");
        llvm::Value* const vj = ctx.builder.CreateLoad(elemType, pj, "vj");
        static_cast<void>(ctx.builder.CreateStore(vj, pi));
        static_cast<void>(ctx.builder.CreateStore(vi, pj));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateSub(iVal, ctx.builder.getInt32(1)), iVar));
        static_cast<void>(ctx.builder.CreateBr(head));
        ctx.builder.SetInsertPoint(exit);
    }


}
