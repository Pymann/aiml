#pragma once
#include <stdint.h>
#include "context.h"
#include <llvm/IR/IRBuilder.h>

namespace BufferImpl {

    // Struct Layout: { i32 size, i32 capacity, i32 readIndex, i32 writeIndex, i8* data }
    // Indices: 0=size, 1=capacity, 2=read, 3=write, 4=data

    inline void alloc(CompilerContext& ctx, llvm::Value* bufPtr, llvm::Value* sizeVal) {
        // Initialize indices
        llvm::Value* const zero = ctx.builder.getInt32(0);
        
        static_cast<void>(ctx.builder.CreateStore(zero, ctx.builder.CreateStructGEP(ctx.getLLVMType("buffer"), bufPtr, 0))); // size
        static_cast<void>(ctx.builder.CreateStore(sizeVal, ctx.builder.CreateStructGEP(ctx.getLLVMType("buffer"), bufPtr, 1))); // capacity
        static_cast<void>(ctx.builder.CreateStore(zero, ctx.builder.CreateStructGEP(ctx.getLLVMType("buffer"), bufPtr, 2))); // read
        static_cast<void>(ctx.builder.CreateStore(zero, ctx.builder.CreateStructGEP(ctx.getLLVMType("buffer"), bufPtr, 3))); // write
        
        // Malloc data — use target's size_t (i64 on x86_64, i32 on wasm32) so
        // the call signature matches the target libc. ZExtOrTrunc handles both
        // widths from sizeVal (i32).
        llvm::Type* const sz = ctx.getSizeType();
        llvm::Function* const mallocFunc = ctx.getFunction("malloc", ctx.builder.getInt8Ty()->getPointerTo(), {sz});
        llvm::Value* const sizeArg = ctx.builder.CreateZExtOrTrunc(sizeVal, sz);
        llvm::Value* const dataPtr = ctx.builder.CreateCall(mallocFunc, {sizeArg});

        static_cast<void>(ctx.builder.CreateStore(dataPtr, ctx.builder.CreateStructGEP(ctx.getLLVMType("buffer"), bufPtr, 4)));
    }

    inline void write(CompilerContext& ctx, llvm::Value* bufPtr, llvm::Value* val, llvm::Type* type) {
        if (bufPtr == nullptr) {
            LOG_ERROR("Buffer pointer is null in write operation");
            return;
        }
        if (val == nullptr) {
            LOG_ERROR("Value is null in write operation for buffer");
            return;
        }
        
        llvm::StructType* const bufType = llvm::cast<llvm::StructType>(ctx.getLLVMType("buffer"));
        
        // Check if it is a Class
        if (type->isStructTy()) {
             llvm::StructType* const st = llvm::cast<llvm::StructType>(type);
             if (st->hasName() && ctx.classes.count(st->getName().str()) != 0U) {
                  // WRITE VERSION (u64)
                  const uint64_t ver = ctx.classes[st->getName().str()].version;
                  
                  // We need to write u64. Recursive call to write? 
                  // or just duplicate primitive write logic for u64?
                  // Recursive is cleaner but beware infinite loop?
                  // write(ctx, bufPtr, const_u64, u64Ty) -> u64 is primitive, so no loop.
                  llvm::Value* const verVal = ctx.builder.getInt64(ver);
                  write(ctx, bufPtr, verVal, ctx.builder.getInt64Ty());
             }
        }

        // Get Write Index
        llvm::Value* const writeIdxPtr = ctx.builder.CreateStructGEP(bufType, bufPtr, 3);
        llvm::Value* const writeIdx = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), writeIdxPtr);
        
        // Calculate Size of Type
        const llvm::DataLayout& dl = ctx.module().getDataLayout();
        const uint64_t typeSize = dl.getTypeAllocSize(type);
        llvm::Value* const typeSizeVal = ctx.builder.getInt32(typeSize);
        
        // spec/11 §Exception Behaviour: writeIndex + sizeof(value) > capacity raises
        // BufferOverflowException (nothing is written).  Skipped in compiler-synthesized helpers,
        // which size their own buffers (a throw there would unwind with the caller's cleanups).
        {
            llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
            if (!(pf->hasInternalLinkage() && pf->getName().starts_with("__aiml_"))) {
                llvm::Value* const capV = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(),
                                        ctx.builder.CreateStructGEP(bufType, bufPtr, 1), "buf_cap");
                llvm::Value* const over = ctx.builder.CreateICmpSGT(ctx.builder.CreateAdd(writeIdx, typeSizeVal), capV, "buf_over");
                AIML::AST::aimlEmitThrowIf(ctx, over, "BufferOverflowException",
                    ctx.builder.CreateGlobalString("buffer write past its capacity (alloc more first)", "buf_over_msg"));
            }
        }

        // Get Data Pointer
        llvm::Value* const dataPtrPtr = ctx.builder.CreateStructGEP(bufType, bufPtr, 4);
        llvm::Value* const dataPtr = ctx.builder.CreateLoad(ctx.builder.getInt8Ty()->getPointerTo(), dataPtrPtr);
        
        // Offset Logic
        llvm::Value* const currentPtr = ctx.builder.CreateInBoundsGEP(ctx.builder.getInt8Ty(), dataPtr, writeIdx);
        
        // Bitcast Data Pointer to Type*
        llvm::Value* const castPtr = ctx.builder.CreateBitCast(currentPtr, type->getPointerTo());
        
        // Store Value
        if (type->isStructTy()) {
             static_cast<void>(ctx.builder.CreateStore(val, castPtr));
        } else {
             static_cast<void>(ctx.builder.CreateStore(val, castPtr));
        }
        
        // Update Write Index
        llvm::Value* const newWriteIdx = ctx.builder.CreateAdd(writeIdx, typeSizeVal);
        static_cast<void>(ctx.builder.CreateStore(newWriteIdx, writeIdxPtr));
        
        // Update Size if needed (max(size, writeIdx))
        llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(bufType, bufPtr, 0);
        llvm::Value* const currentSize = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), sizePtr);
        
        llvm::Value* const isLarger = ctx.builder.CreateICmpSGT(newWriteIdx, currentSize);
        llvm::Value* const maxSize = ctx.builder.CreateSelect(isLarger, newWriteIdx, currentSize);
        static_cast<void>(ctx.builder.CreateStore(maxSize, sizePtr));
    }
    
    inline llvm::Value* read(CompilerContext& ctx, llvm::Value* bufPtr, llvm::Type* type) {
        if (bufPtr == nullptr) {
            LOG_ERROR("Buffer pointer is null in read operation");
            return llvm::Constant::getNullValue(type);
        }
        
        // If Class, Consume Version Header first
        if (type->isStructTy()) {
             llvm::StructType* const st = llvm::cast<llvm::StructType>(type);
             if (st->hasName() && ctx.classes.count(st->getName().str()) != 0U) {
                  // Emits the read that advances past the version header; the value itself is not needed.
                  static_cast<void>(read(ctx, bufPtr, ctx.builder.getInt64Ty()));
             }
        }

        llvm::StructType* const bufType = llvm::cast<llvm::StructType>(ctx.getLLVMType("buffer"));
        
        // Get Read Index
        llvm::Value* const readIdxPtr = ctx.builder.CreateStructGEP(bufType, bufPtr, 2);
        llvm::Value* const readIdx = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), readIdxPtr);
        // spec/11 §Exception Behaviour: reading past the written data raises BufferUnderflowException.
        {
            llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
            if (!(pf->hasInternalLinkage() && pf->getName().starts_with("__aiml_"))) {
                const uint64_t rsz = ctx.module().getDataLayout().getTypeAllocSize(type);
                llvm::Value* const sizeV = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(),
                                         ctx.builder.CreateStructGEP(bufType, bufPtr, 0), "buf_size");
                llvm::Value* const under = ctx.builder.CreateICmpSGT(
                    ctx.builder.CreateAdd(readIdx, ctx.builder.getInt32(static_cast<uint32_t>(rsz))), sizeV, "buf_under");
                AIML::AST::aimlEmitThrowIf(ctx, under, "BufferUnderflowException",
                    ctx.builder.CreateGlobalString("buffer read past the written data", "buf_under_msg"));
            }
        }
        
        // Get Data Pointer
        llvm::Value* const dataPtrPtr = ctx.builder.CreateStructGEP(bufType, bufPtr, 4);
        llvm::Value* const dataPtr = ctx.builder.CreateLoad(ctx.builder.getInt8Ty()->getPointerTo(), dataPtrPtr);
        
        // Offset
        llvm::Value* const currentPtr = ctx.builder.CreateInBoundsGEP(ctx.builder.getInt8Ty(), dataPtr, readIdx);
        
        // Bitcast and Load
        llvm::Value* const castPtr = ctx.builder.CreateBitCast(currentPtr, type->getPointerTo());
        
        llvm::Value* val = nullptr;
        if (type->isPointerTy()) {
             // For pointers (like strings), we stored the pointer value itself (i8*)
             // castPtr is i8** (pointer to pointer-type slot in buffer)
             // So loading from castPtr gives us the i8* value back.
             val = ctx.builder.CreateLoad(type, castPtr); 
        } else {
             val = ctx.builder.CreateLoad(type, castPtr);
        }
        
        // Update Read Index
        const llvm::DataLayout& dl = ctx.module().getDataLayout();
        const uint64_t typeSize = dl.getTypeAllocSize(type);
        llvm::Value* const newReadIdx = ctx.builder.CreateAdd(readIdx, ctx.builder.getInt32(typeSize));
        static_cast<void>(ctx.builder.CreateStore(newReadIdx, readIdxPtr));
        
        return val;
    }

    inline void seek(CompilerContext& ctx, llvm::Value* bufPtr, llvm::Value* pos, bool isRead) {
        llvm::StructType* const bufType = llvm::cast<llvm::StructType>(ctx.getLLVMType("buffer"));
        const int32_t index = isRead ? 2 : 3;
        llvm::Value* const idxPtr = ctx.builder.CreateStructGEP(bufType, bufPtr, index);
        static_cast<void>(ctx.builder.CreateStore(pos, idxPtr));
    }
    
    inline void reset(CompilerContext& ctx, llvm::Value* bufPtr) {
        llvm::StructType* const bufType = llvm::cast<llvm::StructType>(ctx.getLLVMType("buffer"));
        llvm::Value* const zero = ctx.builder.getInt32(0);
        static_cast<void>(ctx.builder.CreateStore(zero, ctx.builder.CreateStructGEP(bufType, bufPtr, 0))); // size
        static_cast<void>(ctx.builder.CreateStore(zero, ctx.builder.CreateStructGEP(bufType, bufPtr, 2))); // read
        static_cast<void>(ctx.builder.CreateStore(zero, ctx.builder.CreateStructGEP(bufType, bufPtr, 3))); // write
    }

    inline llvm::Value* read_versioned(CompilerContext& ctx, llvm::Value* bufPtr, llvm::Type* type, std::function<llvm::Value*(CompilerContext&, std::shared_ptr<AIML::AST::Expr>)> evaluator, llvm::Value* explicitVersion = nullptr) {
        if (bufPtr == nullptr) {
            LOG_ERROR("Buffer pointer is null in read_versioned operation");
            return llvm::Constant::getNullValue(type);
        }
        
        // Only supports Structs (Classes)
        if (!type->isStructTy()) {
             return read(ctx, bufPtr, type);
        }
        
        llvm::StructType* const structTy = llvm::cast<llvm::StructType>(type);
        std::string className;
        if (structTy->hasName()) { className = structTy->getName().str(); }
        
        if (className.empty() || ctx.classes.count(className) == 0U) {
             return read(ctx, bufPtr, type);
        }
        
        // 1. Determine Data Version
        llvm::Value* dataVersion = explicitVersion;
        if (dataVersion == nullptr) {
            // Read from Buffer!
            dataVersion = read(ctx, bufPtr, ctx.builder.getInt64Ty());
        } else {
             // If explicit version provided, we STILL might need to skip the header in buffer if it exists?
             // Standard: "buffer.write" puts header.
             // If user says "read_versioned(Type, 1)", they imply data is v1.
             // Does that data HAVE a header? 
             // If written with `buffer.write`, yes.
             // If crafted manually, maybe not.
             // Let's assume standard flow: consume header anyway?
             // Or assume explicitVersion overrides header reading?
             // If I have logic relying on `read` internally, `read` consumes header.
             // We need `read_primitive` to bypass header check?
             // Current `read` checks `isStructTy`. `u64` is integer, so it won't consume header.
             // So `read(u64)` is safe.
             
             // If explicitVersion is given, we assume the user knows what they are doing.
             // BUT if the buffer HAS a header, we must skip it.
             // Let's look at use case:
             // Migration: read old buffer. Old buffer was written with `buffer.write`. So it HAS header.
             // So we should ALWAYS read the header to advance pointer?
             // But if we override it, we ignore the read value.
             static_cast<void>(read(ctx, bufPtr, ctx.builder.getInt64Ty()));   // advances past the stored version
             // if explicitVersion, use it. Else use fileVer.
             
             // Wait, if explicitVersion provided, maybe we shouldn't read?
             // "read_versioned(Type, ver)" usually implies "Treat data AS version X".
             // Maybe we should just stick to:
             // read_versioned(Type) -> Reads header, uses it.
             // read_versioned(Type, ver) -> Uses 'ver'. Does NOT read header? Or Reads and ignores?
             // If `write` blindly writes header, then `read` MUST blindly consume it to stay in sync.
             // So YES, always consume header for Classes.
        }
        
        auto& classInfo = ctx.classes[className];
        llvm::Value* const alloca = ctx.createEntryAlloca(type, "read_obj");
        
        // Initialize with Defaults
        for(auto& [memName, member] : classInfo.members) {
             llvm::Value* initVal = nullptr;
             if (member.initValue != nullptr) {
                 initVal = evaluator(ctx, member.initValue);
             } else {
                 initVal = llvm::Constant::getNullValue(member.type);
             }
             if (initVal != nullptr) {
                 llvm::Value* const memPtr = ctx.builder.CreateStructGEP(type, alloca, member.index);
                 static_cast<void>(ctx.builder.CreateStore(initVal, memPtr));
             }
        }
        
        std::vector<const CompilerContext::StructMember*> sortedMembers;
        for(auto& [name, member] : classInfo.members) {
             sortedMembers.push_back(&member);
        }
        std::sort(sortedMembers.begin(), sortedMembers.end(), [](const auto* a, const auto* b){
             return a->index < b->index;
        });
        
        for (const auto* member : sortedMembers) {
             // Verify version
             llvm::Function* const func = ctx.builder.GetInsertBlock()->getParent();
             llvm::BasicBlock* const readBlock = llvm::BasicBlock::Create(ctx.context, "ver_read", func);
             llvm::BasicBlock* const skipBlock = llvm::BasicBlock::Create(ctx.context, "ver_skip", func);
             
             llvm::Value* dataVer64 = dataVersion;
             if (dataVersion->getType()->isIntegerTy(32)) {
                  dataVer64 = ctx.builder.CreateZExt(dataVersion, ctx.builder.getInt64Ty(), "ver_ext");
             }
             
             llvm::Value* const verReq = ctx.builder.getInt64(member->version);
             llvm::Value* const cond = ctx.builder.CreateICmpUGE(dataVer64, verReq); 
             
             static_cast<void>(ctx.builder.CreateCondBr(cond, readBlock, skipBlock));
             
             ctx.builder.SetInsertPoint(readBlock);
             // RECURSIVE READ?
             // member->type could be a Struct.
             // If it is a struct, read(member->type) will consume ITS header.
             // This is correct behavior for nested objects!
             
             llvm::Value* val = read(ctx, bufPtr, member->type);
             if (val == nullptr) {
                 LOG_ERROR("Failed to read versioned value from buffer for member index: " + std::to_string(member->index));
                 val = llvm::Constant::getNullValue(member->type);
             }
             llvm::Value* const memPtr = ctx.builder.CreateStructGEP(type, alloca, member->index);
             static_cast<void>(ctx.builder.CreateStore(val, memPtr));
             static_cast<void>(ctx.builder.CreateBr(skipBlock));
             
             ctx.builder.SetInsertPoint(skipBlock);
        }
        
        return ctx.builder.CreateLoad(type, alloca, "read_res");
    }

}
