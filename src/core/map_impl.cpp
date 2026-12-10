#include "map_impl.h"
#include <iostream>

namespace MapImpl {

    llvm::StructType* getMapStructType(CompilerContext& ctx, llvm::Type* keyType, llvm::Type* valType) {
        // Try to find named struct first
        // We need to know the name format used in context.h: "map_Key_Val"
        // But we don't have the string names of types here easily unless we pass them.
        // However, we can reconstruct the generic struct if needed.
        // BETTER: The caller should pass the StructType if known.
        // But for now, let's just make sure the structural layout is IDENTICAL.
        
        std::vector<llvm::Type*> members;
        members.push_back(ctx.builder.getInt32Ty()); // size
        members.push_back(ctx.builder.getInt32Ty()); // capacity
        members.push_back(ctx.builder.getInt8Ty()->getPointerTo()); // occupied (i8*)
        
        // Keys and Values are pointers to K and V
        // For opaque pointers, these are just ptr. 
        // In Context.h: members.push_back(llvm::PointerType::get(context, 0));
        members.push_back(llvm::PointerType::get(ctx.context, 0)); // keys
        members.push_back(llvm::PointerType::get(ctx.context, 0)); // values
        
        return llvm::StructType::get(ctx.context, members);
    }

    void initMap(CompilerContext& ctx, llvm::Value* mapPtr, llvm::Type* keyType, llvm::Type* valType, int32_t initialCapacity) {
        llvm::StructType* const structType = getMapStructType(ctx, keyType, valType);
        
        // Use the actual type of mapPtr if it is a pointer to a struct
        llvm::Type* const mapPtrType = mapPtr->getType();
        if (mapPtrType->isPointerTy()) {
             // We can't easily get the element type of an opaque pointer.
             // But we can assume mapPtr points to the correct struct.
             // Use structType for GEP.
        }

        llvm::Type* const sz  = ctx.getSizeType();
        llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);

        // 1. Set Size = 0
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(structType, mapPtr, 0, "sizePtr");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), sizePtr));

        // 2. Set Capacity
        llvm::Value* const capPtr = ctx.builder.CreateStructGEP(structType, mapPtr, 1, "capPtr");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(initialCapacity), capPtr));

        // All size arithmetic uses size_t (i64 on x86_64, i32 on wasm32) so
        // the malloc/calloc call signatures match. Hardcoded i64 silently
        // produced an `unreachable` stub on wasm32. Same class of bug as the
        // list_impl initList fix.
        llvm::Value* const capVal   = ctx.builder.getInt32(initialCapacity);
        llvm::Value* const capValSz = ctx.builder.CreateZExtOrTrunc(capVal, sz);

        // 3. Alloc Occupied (i8 array)
        llvm::Function* const callocFunc = ctx.getFunction("calloc", ptrTy, {sz, sz});
        llvm::Value* const occupiedPtr = ctx.builder.CreateCall(
            callocFunc,
            {capValSz, llvm::ConstantInt::get(sz, 1)});

        llvm::Value* const occMember = ctx.builder.CreateStructGEP(structType, mapPtr, 2, "occPtr");
        static_cast<void>(ctx.builder.CreateStore(occupiedPtr, occMember));

        // 4. Alloc Keys
        llvm::Value* const keyOne = ctx.builder.CreateConstInBoundsGEP1_32(
            keyType, llvm::Constant::getNullValue(keyType->getPointerTo()), 1);
        llvm::Value* const keySize = ctx.builder.CreatePtrToInt(keyOne, sz);
        llvm::Function* const mallocFunc = ctx.getFunction("malloc", ptrTy, {sz});

        llvm::Value* const keysSizeTotal = ctx.builder.CreateMul(keySize, capValSz);
        llvm::Value* const keysPtrRaw    = ctx.builder.CreateCall(mallocFunc, {keysSizeTotal});
        llvm::Value* const keysPtr       = keysPtrRaw;

        llvm::Value* const keysMember = ctx.builder.CreateStructGEP(structType, mapPtr, 3, "keysPtr");
        static_cast<void>(ctx.builder.CreateStore(keysPtr, keysMember));

        // 5. Alloc Values
        llvm::Value* const valOne = ctx.builder.CreateConstInBoundsGEP1_32(
            valType, llvm::Constant::getNullValue(valType->getPointerTo()), 1);
        llvm::Value* const valSize = ctx.builder.CreatePtrToInt(valOne, sz);

        llvm::Value* const valsSizeTotal = ctx.builder.CreateMul(valSize, capValSz);
        llvm::Value* const valsPtr       = ctx.builder.CreateCall(mallocFunc, {valsSizeTotal});
        
        llvm::Value* const dataPtrMember = ctx.builder.CreateStructGEP(structType, mapPtr, 4, "valsPtr");
        static_cast<void>(ctx.builder.CreateStore(valsPtr, dataPtrMember));
    }
    
    static llvm::Value* compareKeys(CompilerContext& ctx, llvm::Value* k1, llvm::Value* k2, const llvm::Type* keyType) {
        if (keyType->isIntegerTy()) {
            return ctx.builder.CreateICmpEQ(k1, k2, "key_eq");
        } else if (keyType->isPointerTy()) {
             // Assume string (i8*)
             // Use strcmp
             llvm::Type* const i8Ptr = ctx.builder.getInt8Ty()->getPointerTo();
             llvm::Function* const strcmpFunc = ctx.getFunction("strcmp", ctx.builder.getInt32Ty(), {i8Ptr, i8Ptr});
             llvm::Value* const res = ctx.builder.CreateCall(strcmpFunc, {k1, k2});
             return ctx.builder.CreateICmpEQ(res, ctx.builder.getInt32(0), "str_eq");
        } else {
            // No other case.
        }
        return ctx.builder.getInt1(false);
    }

    llvm::Value* getSize(CompilerContext& ctx, llvm::Value* mapPtr, llvm::StructType* mapType) {
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(mapType, mapPtr, 0, "sizePtr");
        return ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "size_val");
    }

    // spec/61 §8: a map<string:*> OWNS its string keys, and a map<*:string> OWNS its string
    // values — put DUPS them (fresh RC copy) so the caller keeps pure borrow semantics regardless
    // of call depth (the ManaPool.add_color→colors.put helper-indirection bug: the key's real
    // owner is a frame up, out of reach of any caller-side drop-suppression). Ownership is then
    // reclaimed symmetrically in remove() and aiml_map_free() (dense [0,size) walk).
    static llvm::Value* dupIfString(CompilerContext& ctx, llvm::Value* v, bool isStr) {
        if (!isStr) { return v; }
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Value* const asP = v->getType() == i8p ? v : ctx.builder.CreateBitCast(v, i8p);
        llvm::Function* const dup = ctx.getFunction("aiml_str_dup", i8p, {i8p});
        llvm::Value* const copy = ctx.builder.CreateCall(dup, { asP }, "map_str_own");
        return v->getType() == i8p ? copy : ctx.builder.CreateBitCast(copy, v->getType());
    }
    static void decrefIfString(CompilerContext& ctx, llvm::Value* v, bool isStr) {
        if (!isStr) { return; }
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Value* const asP = v->getType() == i8p ? v : ctx.builder.CreateBitCast(v, i8p);
        llvm::Function* const dec = ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8p});
        static_cast<void>(ctx.builder.CreateCall(dec, { asP }));
    }

    // Release the value stored in valSlot per relKind (see map_impl.h).
    static void releaseValSlot(CompilerContext& ctx, llvm::Value* valSlot, llvm::Type* valType,
                               llvm::Value* relDesc, int32_t relN, int32_t relKind) {
        if (relKind == 0 || (relDesc == nullptr && relKind != 3 && relKind != 6)) { return; }
        auto* const i8p = llvm::PointerType::get(ctx.context, 0);
        if (relKind == 6) {   // owning interface fat pointer {obj, vtable}
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_iface_elem_free", ctx.builder.getVoidTy(),
                {i8p, ctx.builder.getInt32Ty()}), { valSlot, ctx.builder.getInt32(relN) }));
            return;
        }
        if (relKind == 3 && valType->isPointerTy()) {
            // owning ptr<T> box value: free its fields (if any) and the shell
            llvm::Value* const box = ctx.builder.CreateLoad(valType, valSlot, "map_rel_box");
            llvm::Function* const fn = ctx.builder.GetInsertBlock()->getParent();
            llvm::BasicBlock* const relBB = llvm::BasicBlock::Create(ctx.context, "map_box_rel", fn);
            llvm::BasicBlock* const doneBB = llvm::BasicBlock::Create(ctx.context, "map_box_done", fn);
            static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateIsNotNull(box), relBB, doneBB));
            ctx.builder.SetInsertPoint(relBB);
            if (relDesc != nullptr) { static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                {i8p, i8p, ctx.builder.getInt32Ty()}), { box, relDesc, ctx.builder.getInt32(relN) })); }
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p}), { box }));
            static_cast<void>(ctx.builder.CreateBr(doneBB));
            ctx.builder.SetInsertPoint(doneBB);
            return;
        }
        if (relKind == 1) {
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                {i8p, i8p, ctx.builder.getInt32Ty()}), { valSlot, relDesc, ctx.builder.getInt32(relN) }));
        } else if (relKind == 2 && valType->isPointerTy()) {
            llvm::Value* const v = ctx.builder.CreateLoad(valType, valSlot, "map_rel_obj");
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_model_decref", ctx.builder.getVoidTy(),
                {i8p, i8p, ctx.builder.getInt32Ty()}), { v, relDesc, ctx.builder.getInt32(relN) }));
        } else {
            // No other case.
        }
    }

    void put(CompilerContext& ctx, llvm::Value* mapPtr, llvm::Value* keyVal, llvm::Value* valVal, llvm::StructType* mapType, bool valIsString,
             llvm::Value* relDesc, int32_t relN, int32_t relKind) {
        // Implement Put (Linear Scan)
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(mapType, mapPtr, 0, "sizePtr");
        llvm::Value* const capPtr = ctx.builder.CreateStructGEP(mapType, mapPtr, 1, "capPtr");
        
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr, "size");
        llvm::Value* const capVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), capPtr, "capacity");

        llvm::Value* const keysPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 3), "keysBase");
        llvm::Value* const valsPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 4), "valsBase");

        llvm::Type* const keyType = keyVal->getType();
        llvm::Type* const valType = valVal->getType();

        // Check if key exists loop
        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const loopBB = llvm::BasicBlock::Create(ctx.context, "put_loop", parentFunc);
        llvm::BasicBlock* const checkBB = llvm::BasicBlock::Create(ctx.context, "put_check", parentFunc);
        llvm::BasicBlock* const foundBB = llvm::BasicBlock::Create(ctx.context, "put_found", parentFunc);
        llvm::BasicBlock* const nextIterBB = llvm::BasicBlock::Create(ctx.context, "put_next", parentFunc);
        llvm::BasicBlock* const notFoundBB = llvm::BasicBlock::Create(ctx.context, "put_not_found", parentFunc);
        llvm::BasicBlock* const endBB = llvm::BasicBlock::Create(ctx.context, "put_end", parentFunc);
        
        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "i_put");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));

        static_cast<void>(ctx.builder.CreateBr(loopBB));

        ctx.builder.SetInsertPoint(loopBB);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar);
        llvm::Value* const cond = ctx.builder.CreateICmpSLT(iVal, sizeVal);
        static_cast<void>(ctx.builder.CreateCondBr(cond, checkBB, notFoundBB));

        ctx.builder.SetInsertPoint(checkBB);
        // Load key[i]
        llvm::Value* const keySlot = ctx.builder.CreateInBoundsGEP(keyType, keysPtr, iVal);
        llvm::Value* const existingKey = ctx.builder.CreateLoad(keyType, keySlot);
        
        // Compare
        llvm::Value* const code = compareKeys(ctx, keyVal, existingKey, keyType);
        static_cast<void>(ctx.builder.CreateCondBr(code, foundBB, nextIterBB));
        
        ctx.builder.SetInsertPoint(nextIterBB);
        llvm::Value* const nextI = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(nextI, iVar));
        static_cast<void>(ctx.builder.CreateBr(loopBB));

        // Found: Update Value. The key already exists (map-owned) — leave it. For a string value
        // the map owns the old value → decref it before overwriting with a fresh dup (§8).
        ctx.builder.SetInsertPoint(foundBB);
        llvm::Value* const valSlot = ctx.builder.CreateInBoundsGEP(valType, valsPtr, iVal);
        if (valIsString) {
            llvm::Value* const oldVal = ctx.builder.CreateLoad(valType, valSlot, "map_old_val");
            decrefIfString(ctx, oldVal, true);
        }
        // spec/61 §5.5 replace-old: the new value is already secured → always release the old one.
        releaseValSlot(ctx, valSlot, valType, relDesc, relN, relKind);
        static_cast<void>(ctx.builder.CreateStore(dupIfString(ctx, valVal, valIsString), valSlot));
        static_cast<void>(ctx.builder.CreateBr(endBB));

        // Not Found: Append
        ctx.builder.SetInsertPoint(notFoundBB);
        
        // Check Capacity
        llvm::BasicBlock* const growBB = llvm::BasicBlock::Create(ctx.context, "put_grow", parentFunc);
        llvm::BasicBlock* const appendBB = llvm::BasicBlock::Create(ctx.context, "put_append", parentFunc);
        
        llvm::Value* const isFull = ctx.builder.CreateICmpEQ(sizeVal, capVal);
        static_cast<void>(ctx.builder.CreateCondBr(isFull, growBB, appendBB));
        
        ctx.builder.SetInsertPoint(growBB);
        // Simple grow: Realloc keys and values
        // Ensure minimum capacity of 4 to handle zero-initialized maps (capacity=0)
        llvm::Value* const doubled = ctx.builder.CreateMul(capVal, ctx.builder.getInt32(2));
        llvm::Value* const newCap = ctx.builder.CreateSelect(
            ctx.builder.CreateICmpSGT(doubled, ctx.builder.getInt32(3)),
            doubled, ctx.builder.getInt32(4), "growCap");
        static_cast<void>(ctx.builder.CreateStore(newCap, capPtr));
        
        // Use target's size_t for realloc/ptrToInt arithmetic.
        llvm::Type* const sz = ctx.getSizeType();
        llvm::Function* const reallocFunc = ctx.getFunction("realloc", llvm::PointerType::get(ctx.context, 0),
                {llvm::PointerType::get(ctx.context, 0), sz});

        // Keys realloc
        llvm::Value* const keyOne = ctx.builder.CreateConstInBoundsGEP1_32(keyType, llvm::Constant::getNullValue(keyType->getPointerTo()), 1);
        llvm::Value* const keySize = ctx.builder.CreatePtrToInt(keyOne, sz);
        llvm::Value* const newKeysSize = ctx.builder.CreateMul(keySize, ctx.builder.CreateZExtOrTrunc(newCap, sz));

        llvm::Value* const keysMember = ctx.builder.CreateStructGEP(mapType, mapPtr, 3);
        llvm::Value* const oldKeys = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), keysMember);
        llvm::Value* const newKeys = ctx.builder.CreateCall(reallocFunc, {oldKeys, newKeysSize});
        static_cast<void>(ctx.builder.CreateStore(newKeys, keysMember));

        // Values realloc
        llvm::Value* const valOne = ctx.builder.CreateConstInBoundsGEP1_32(valType, llvm::Constant::getNullValue(valType->getPointerTo()), 1);
        llvm::Value* const valSize = ctx.builder.CreatePtrToInt(valOne, sz);
        llvm::Value* const newValsSize = ctx.builder.CreateMul(valSize, ctx.builder.CreateZExtOrTrunc(newCap, sz));
        
        llvm::Value* const valsMember = ctx.builder.CreateStructGEP(mapType, mapPtr, 4);
        llvm::Value* const oldVals = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), valsMember);
        llvm::Value* const newVals = ctx.builder.CreateCall(reallocFunc, {oldVals, newValsSize});
        static_cast<void>(ctx.builder.CreateStore(newVals, valsMember));
        
        static_cast<void>(ctx.builder.CreateBr(appendBB));
        
        ctx.builder.SetInsertPoint(appendBB);
        // Reload bases
        llvm::Value* const keysBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 3));
        llvm::Value* const valsBase = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 4));
        
        // Reload Size (it hasn't changed, but just to be safe if optimized away)
        // Actually sizeVal is cached from entry, it is valid as long as we don't change size before here.
        
        // Append a NEW entry — the map takes ownership of string key/value via a fresh dup (§8),
        // so the caller's local/temp is a pure borrow that frees on its own scope-drop.
        const bool keyIsStr = keyType->isPointerTy();
        llvm::Value* const keyDest = ctx.builder.CreateInBoundsGEP(keyType, keysBase, sizeVal);
        static_cast<void>(ctx.builder.CreateStore(dupIfString(ctx, keyVal, keyIsStr), keyDest));

        llvm::Value* const valDest = ctx.builder.CreateInBoundsGEP(valType, valsBase, sizeVal);
        static_cast<void>(ctx.builder.CreateStore(dupIfString(ctx, valVal, valIsString), valDest));

        llvm::Value* const newSize = ctx.builder.CreateAdd(sizeVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(newSize, sizePtr));
        
        static_cast<void>(ctx.builder.CreateBr(endBB));
        
        ctx.builder.SetInsertPoint(endBB);
    }

    llvm::Value* get(CompilerContext& ctx, llvm::Value* mapPtr, llvm::Value* keyVal, llvm::Type* valType, llvm::StructType* mapType, bool slotAddr) {
        // Return Value* (loaded) or default (0)
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), ctx.builder.CreateStructGEP(mapType, mapPtr, 0));
        llvm::Value* const keysPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 3));
        llvm::Value* const valsPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 4));

        llvm::Type* const keyType = keyVal->getType();

        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const loopBB = llvm::BasicBlock::Create(ctx.context, "get_loop", parentFunc);
        llvm::BasicBlock* const checkBB = llvm::BasicBlock::Create(ctx.context, "get_check", parentFunc);
        llvm::BasicBlock* const foundBB = llvm::BasicBlock::Create(ctx.context, "get_found", parentFunc);
        llvm::BasicBlock* const endBB = llvm::BasicBlock::Create(ctx.context, "get_end", parentFunc);
        
        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "i_get");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));
        
        // Result var
        llvm::Type* const resTy = slotAddr ? llvm::PointerType::get(ctx.context, 0) : valType;
        llvm::Value* const resVar = ctx.createEntryAlloca(resTy, "res_get");
        // Default value: 0 or empty string?
        // use generic null
        static_cast<void>(ctx.builder.CreateStore(llvm::Constant::getNullValue(resTy), resVar));

        static_cast<void>(ctx.builder.CreateBr(loopBB));
        
        ctx.builder.SetInsertPoint(loopBB);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar);
        llvm::Value* const cond = ctx.builder.CreateICmpSLT(iVal, sizeVal);
        static_cast<void>(ctx.builder.CreateCondBr(cond, checkBB, endBB)); // If not found, go to end (returns default)

        ctx.builder.SetInsertPoint(checkBB);
        llvm::Value* const keySlot = ctx.builder.CreateInBoundsGEP(keyType, keysPtr, iVal);
        llvm::Value* const existingKey = ctx.builder.CreateLoad(keyType, keySlot);
        
        llvm::Value* const code = compareKeys(ctx, keyVal, existingKey, keyType);
        
        llvm::BasicBlock* const nextIterBB = llvm::BasicBlock::Create(ctx.context, "get_next", parentFunc);
        static_cast<void>(ctx.builder.CreateCondBr(code, foundBB, nextIterBB));
        
        ctx.builder.SetInsertPoint(foundBB);
        llvm::Value* const valSlot = ctx.builder.CreateInBoundsGEP(valType, valsPtr, iVal);
        llvm::Value* const val = slotAddr ? valSlot : ctx.builder.CreateLoad(valType, valSlot);
        static_cast<void>(ctx.builder.CreateStore(val, resVar));
        static_cast<void>(ctx.builder.CreateBr(endBB));
        
        ctx.builder.SetInsertPoint(nextIterBB);
        llvm::Value* const nextI = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(nextI, iVar));
        static_cast<void>(ctx.builder.CreateBr(loopBB));
        
        ctx.builder.SetInsertPoint(endBB);
        return ctx.builder.CreateLoad(resTy, resVar, "get_res");
    }

    llvm::Value* contains(CompilerContext& ctx, llvm::Value* mapPtr, llvm::Value* keyVal, llvm::StructType* mapType) {
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), ctx.builder.CreateStructGEP(mapType, mapPtr, 0));
        llvm::Value* const keysPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 3));
        
        llvm::Type* const keyType = keyVal->getType();
        
        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const loopBB = llvm::BasicBlock::Create(ctx.context, "cont_loop", parentFunc);
        llvm::BasicBlock* const checkBB = llvm::BasicBlock::Create(ctx.context, "cont_check", parentFunc);
        llvm::BasicBlock* const foundBB = llvm::BasicBlock::Create(ctx.context, "cont_found", parentFunc);
        llvm::BasicBlock* const endBB = llvm::BasicBlock::Create(ctx.context, "cont_end", parentFunc);
        
        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "i_cont");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));
        
        // Result i1
        llvm::Value* const resVar = ctx.createEntryAlloca(ctx.builder.getInt1Ty(), "res_cont");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt1(false), resVar));
        
        static_cast<void>(ctx.builder.CreateBr(loopBB));
        
        ctx.builder.SetInsertPoint(loopBB);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar);
        llvm::Value* const cond = ctx.builder.CreateICmpSLT(iVal, sizeVal);
        static_cast<void>(ctx.builder.CreateCondBr(cond, checkBB, endBB));
        
        ctx.builder.SetInsertPoint(checkBB);
        llvm::Value* const keySlot = ctx.builder.CreateInBoundsGEP(keyType, keysPtr, iVal);
        llvm::Value* const existingKey = ctx.builder.CreateLoad(keyType, keySlot);
        llvm::Value* const code = compareKeys(ctx, keyVal, existingKey, keyType);
        
        llvm::BasicBlock* const nextIterBB = llvm::BasicBlock::Create(ctx.context, "cont_next", parentFunc);
        static_cast<void>(ctx.builder.CreateCondBr(code, foundBB, nextIterBB));
        
        ctx.builder.SetInsertPoint(foundBB);
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt1(true), resVar));
        static_cast<void>(ctx.builder.CreateBr(endBB));
        
        ctx.builder.SetInsertPoint(nextIterBB);
        llvm::Value* const nextI = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(nextI, iVar));
        static_cast<void>(ctx.builder.CreateBr(loopBB));
        
        ctx.builder.SetInsertPoint(endBB);
        return ctx.builder.CreateLoad(ctx.builder.getInt1Ty(), resVar);
    }
    
    // spec/10: `clear` empties the map.  The entries are freed INDIVIDUALLY (as in
    // `remove`) before the size goes to 0 — a bare size=0 would be a leak per
    // key and value.  `map` had no `clear` until 2026-11-01 (backlog item 8).
    void clear(CompilerContext& ctx, llvm::Value* mapPtr, llvm::Type* keyType, llvm::Type* valType,
               llvm::StructType* mapType, bool keyIsString, bool valIsString,
               llvm::Value* relDesc, int32_t relN, int32_t relKind) {
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(mapType, mapPtr, 0, "clr_sizePtr");
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr);
        llvm::Value* const keysPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0),
                                                      ctx.builder.CreateStructGEP(mapType, mapPtr, 3));
        llvm::Value* const valsPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0),
                                                      ctx.builder.CreateStructGEP(mapType, mapPtr, 4));

        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const loopBB = llvm::BasicBlock::Create(ctx.context, "clr_loop", parentFunc);
        llvm::BasicBlock* const bodyBB = llvm::BasicBlock::Create(ctx.context, "clr_body", parentFunc);
        llvm::BasicBlock* const endBB  = llvm::BasicBlock::Create(ctx.context, "clr_end", parentFunc);

        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "i_clr");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));
        static_cast<void>(ctx.builder.CreateBr(loopBB));

        ctx.builder.SetInsertPoint(loopBB);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar);
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(iVal, sizeVal), bodyBB, endBB));

        ctx.builder.SetInsertPoint(bodyBB);
        if (keyIsString) {
            llvm::Value* const keySlot = ctx.builder.CreateInBoundsGEP(keyType, keysPtr, iVal);
            decrefIfString(ctx, ctx.builder.CreateLoad(keyType, keySlot), true);
        }
        llvm::Value* const valSlot = ctx.builder.CreateInBoundsGEP(valType, valsPtr, iVal);
        if (valIsString) { decrefIfString(ctx, ctx.builder.CreateLoad(valType, valSlot), true); }
        releaseValSlot(ctx, valSlot, valType, relDesc, relN, relKind);
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1)), iVar));
        static_cast<void>(ctx.builder.CreateBr(loopBB));

        ctx.builder.SetInsertPoint(endBB);
        // Capacity and buffer stay: the map is immediately usable again afterwards.
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), sizePtr));
    }

    void remove(CompilerContext& ctx, llvm::Value* mapPtr, llvm::Value* keyVal, llvm::Type* valType, llvm::StructType* mapType, bool valIsString,
                llvm::Value* relDesc, int32_t relN, int32_t relKind) {
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(mapType, mapPtr, 0, "sizePtr");
        llvm::Value* const sizeVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr);
        
        llvm::Value* const keysPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 3));
        llvm::Value* const valsPtr = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), ctx.builder.CreateStructGEP(mapType, mapPtr, 4));
        
        llvm::Type* const keyType = keyVal->getType();

        llvm::Function* const parentFunc = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const loopBB = llvm::BasicBlock::Create(ctx.context, "rm_loop", parentFunc);
        llvm::BasicBlock* const checkBB = llvm::BasicBlock::Create(ctx.context, "rm_check", parentFunc);
        llvm::BasicBlock* const foundBB = llvm::BasicBlock::Create(ctx.context, "rm_found", parentFunc);
        llvm::BasicBlock* const endBB = llvm::BasicBlock::Create(ctx.context, "rm_end", parentFunc);
        
        llvm::Value* const iVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "i_rm");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iVar));

        static_cast<void>(ctx.builder.CreateBr(loopBB));

        ctx.builder.SetInsertPoint(loopBB);
        llvm::Value* const iVal = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), iVar);
        llvm::Value* const cond = ctx.builder.CreateICmpSLT(iVal, sizeVal);
        static_cast<void>(ctx.builder.CreateCondBr(cond, checkBB, endBB));

        ctx.builder.SetInsertPoint(checkBB);
        llvm::Value* const keySlot = ctx.builder.CreateInBoundsGEP(keyType, keysPtr, iVal);
        llvm::Value* const existingKey = ctx.builder.CreateLoad(keyType, keySlot);
        llvm::Value* const code = compareKeys(ctx, keyVal, existingKey, keyType);
        
        llvm::BasicBlock* const nextIterBB = llvm::BasicBlock::Create(ctx.context, "rm_next", parentFunc);
        static_cast<void>(ctx.builder.CreateCondBr(code, foundBB, nextIterBB));

        ctx.builder.SetInsertPoint(foundBB);
        // Found: the map owns the removed string key/value → decref them before the slot is
        // overwritten by the memmove shift (§8). existingKey is loaded above; reload the value.
        if (keyType->isPointerTy()) {
            decrefIfString(ctx, existingKey, true);
        }
        if (valIsString) {
            llvm::Value* const remValSlot = ctx.builder.CreateInBoundsGEP(valType, valsPtr, iVal);
            llvm::Value* const remVal = ctx.builder.CreateLoad(valType, remValSlot, "rm_val");
            decrefIfString(ctx, remVal, true);
        }
        // spec/61 §5.4/§5.7: release the removed value per its class BEFORE the shift (moved entries are not re-released).
        releaseValSlot(ctx, ctx.builder.CreateInBoundsGEP(valType, valsPtr, iVal), valType, relDesc, relN, relKind);
        // Found: Shift [i+1, size] to [i]

        llvm::Value* const nextIdx = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        llvm::Value* const count = ctx.builder.CreateSub(sizeVal, nextIdx); // Items to move
        
        // Move Keys
        llvm::Value* const keyDest = ctx.builder.CreateInBoundsGEP(keyType, keysPtr, iVal);
        llvm::Value* const keySrc = ctx.builder.CreateInBoundsGEP(keyType, keysPtr, nextIdx);
        
        llvm::Type* const sz = ctx.getSizeType();
        llvm::Value* const keyOne = ctx.builder.CreateConstInBoundsGEP1_32(keyType, llvm::Constant::getNullValue(keyType->getPointerTo()), 1);
        llvm::Value* const keySize = ctx.builder.CreatePtrToInt(keyOne, sz);
        llvm::Value* const keyBytes = ctx.builder.CreateMul(ctx.builder.CreateZExtOrTrunc(count, sz), keySize);

        llvm::Function* const memmoveFunc = ctx.getFunction("memmove", llvm::PointerType::get(ctx.context, 0),
             {llvm::PointerType::get(ctx.context, 0), llvm::PointerType::get(ctx.context, 0), sz});

        static_cast<void>(ctx.builder.CreateCall(memmoveFunc, {keyDest, keySrc, keyBytes}));

        // Move Values
        llvm::Value* const valDest = ctx.builder.CreateInBoundsGEP(valType, valsPtr, iVal);
        llvm::Value* const valSrc = ctx.builder.CreateInBoundsGEP(valType, valsPtr, nextIdx);

        llvm::Value* const valOne = ctx.builder.CreateConstInBoundsGEP1_32(valType, llvm::Constant::getNullValue(valType->getPointerTo()), 1);
        llvm::Value* const elemsSize = ctx.builder.CreatePtrToInt(valOne, sz);
        llvm::Value* const valBytes = ctx.builder.CreateMul(ctx.builder.CreateZExtOrTrunc(count, sz), elemsSize);
        
        static_cast<void>(ctx.builder.CreateCall(memmoveFunc, {valDest, valSrc, valBytes}));
        
        // Decrement Size
        llvm::Value* const newSize = ctx.builder.CreateSub(sizeVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(newSize, sizePtr));
        
        static_cast<void>(ctx.builder.CreateBr(endBB));
        
        ctx.builder.SetInsertPoint(nextIterBB);
        // RECALCULATE nextI here because nextIdx from foundBB does not dominate this block!
        llvm::Value* const nextI = ctx.builder.CreateAdd(iVal, ctx.builder.getInt32(1));
        static_cast<void>(ctx.builder.CreateStore(nextI, iVar)); // i++
        static_cast<void>(ctx.builder.CreateBr(loopBB));
        
        ctx.builder.SetInsertPoint(endBB);
    }

}
