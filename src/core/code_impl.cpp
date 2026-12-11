#include "code_impl.h"
#include "list_impl.h"
#include <llvm/IR/IRBuilder.h>

namespace CodeImpl {

// ---------------------------------------------------------------------------
// Field indices in __aiml_code_t
// { i8* id, i8* start_call, i8* code_chunks, i8* data_chunks, i8 new_context }
// ---------------------------------------------------------------------------
enum class Field : unsigned {
    ID = 0, START_CALL = 1, CODE_CHUNKS = 2, DATA_CHUNKS = 3, NEW_CONTEXT = 4
};

// ---------------------------------------------------------------------------
// getStructType
// ---------------------------------------------------------------------------
// Returns (creates on first call) the __aiml_code_t struct type.
static llvm::StructType* getStructType(CompilerContext& ctx) {
    if (auto* const ty = llvm::StructType::getTypeByName(ctx.context, "__aiml_code_t"); ty != nullptr) {
        return ty;
    }
    llvm::Type* const i8p = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();
    llvm::Type* const i8  = llvm::Type::getInt8Ty(ctx.context);
    return llvm::StructType::create(ctx.context, {i8p, i8p, i8p, i8p, i8}, "__aiml_code_t");
}

// ---------------------------------------------------------------------------
// emitNewFn
// __aiml_code_new(i8* id, i8* start_call, i8* code_chunks, i8* data_chunks, i8 new_context) -> i8*
// Allocates __aiml_code_t on the heap, stores all 5 fields, returns raw i8*.
// ---------------------------------------------------------------------------
static llvm::Function* emitNewFn(CompilerContext& ctx) {
    if (auto* const f = ctx.module().getFunction("__aiml_code_new"); f != nullptr) { return f; }

    llvm::Type*       const i8p    = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();
    llvm::Type*       const i8     = llvm::Type::getInt8Ty(ctx.context);
    llvm::Type*       const sz     = ctx.getSizeType();  // size_t for target libc
    llvm::StructType* const codeTy = getStructType(ctx);

    auto savedIP = ctx.builder.saveIP();

    auto* const ft = llvm::FunctionType::get(i8p, {i8p, i8p, i8p, i8p, i8}, false);
    auto* fn = llvm::Function::Create(ft, llvm::Function::InternalLinkage,
                                      "__aiml_code_new", ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);

    auto* const entry = llvm::BasicBlock::Create(ctx.context, "entry", fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::DataLayout dl(ctx.module().getDataLayout());
    const uint64_t structBytes = dl.getTypeAllocSize(codeTy);
    llvm::Function* const mallocFn = ctx.getFunction("malloc", i8p, {sz});
    llvm::Value* const raw     = ctx.builder.CreateCall(mallocFn,
                               {ctx.getSizeConst(structBytes)}, "code_raw");
    llvm::Value* const codePtr = ctx.builder.CreateBitCast(raw, codeTy->getPointerTo(), "code_ptr");

    static_cast<void>(ctx.builder.CreateStore(fn->getArg(0),
        ctx.builder.CreateStructGEP(codeTy, codePtr, static_cast<unsigned>(Field::ID),          "id_gep")));
    static_cast<void>(ctx.builder.CreateStore(fn->getArg(1),
        ctx.builder.CreateStructGEP(codeTy, codePtr, static_cast<unsigned>(Field::START_CALL),  "sc_gep")));
    static_cast<void>(ctx.builder.CreateStore(fn->getArg(2),
        ctx.builder.CreateStructGEP(codeTy, codePtr, static_cast<unsigned>(Field::CODE_CHUNKS), "cc_gep")));
    static_cast<void>(ctx.builder.CreateStore(fn->getArg(3),
        ctx.builder.CreateStructGEP(codeTy, codePtr, static_cast<unsigned>(Field::DATA_CHUNKS), "dc_gep")));
    static_cast<void>(ctx.builder.CreateStore(fn->getArg(4),
        ctx.builder.CreateStructGEP(codeTy, codePtr, static_cast<unsigned>(Field::NEW_CONTEXT), "nc_gep")));

    static_cast<void>(ctx.builder.CreateRet(raw));
    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ---------------------------------------------------------------------------
// emitExecFn — __aiml_code_exec(i8* code) -> i32
// Delegates to C runtime: int aiml_exec_code(void*)
// ---------------------------------------------------------------------------
static llvm::Function* emitExecFn(CompilerContext& ctx) {
    if (auto* const f = ctx.module().getFunction("__aiml_code_exec"); f != nullptr) { return f; }

    llvm::Type* const i8p = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();
    llvm::Type* const i32 = llvm::Type::getInt32Ty(ctx.context);

    auto savedIP = ctx.builder.saveIP();

    auto* const ft = llvm::FunctionType::get(i32, {i8p}, false);
    auto* fn = llvm::Function::Create(ft, llvm::Function::InternalLinkage,
                                      "__aiml_code_exec", ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);

    auto* const entry = llvm::BasicBlock::Create(ctx.context, "entry", fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Function* const cFn = ctx.getFunction("aiml_exec_code", i32, {i8p});
    llvm::Value* const rc     = ctx.builder.CreateCall(cFn, {fn->getArg(0)}, "rc");
    static_cast<void>(ctx.builder.CreateRet(rc));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ---------------------------------------------------------------------------
// emitContainsFn — __aiml_code_contains(i8* code, i8* needle) -> i8
// Delegates to C runtime: int aiml_code_contains(void*, const char*)
// ---------------------------------------------------------------------------
static llvm::Function* emitContainsFn(CompilerContext& ctx) {
    if (auto* const f = ctx.module().getFunction("__aiml_code_contains"); f != nullptr) { return f; }

    llvm::Type* const i8p = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();
    llvm::Type* const i8  = llvm::Type::getInt8Ty(ctx.context);
    llvm::Type* const i32 = llvm::Type::getInt32Ty(ctx.context);

    auto savedIP = ctx.builder.saveIP();

    auto* const ft = llvm::FunctionType::get(i8, {i8p, i8p}, false);
    auto* fn = llvm::Function::Create(ft, llvm::Function::InternalLinkage,
                                      "__aiml_code_contains", ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);

    auto* const entry = llvm::BasicBlock::Create(ctx.context, "entry", fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Function* const cFn = ctx.getFunction("aiml_code_contains", i32, {i8p, i8p});
    llvm::Value* const res    = ctx.builder.CreateCall(cFn, {fn->getArg(0), fn->getArg(1)}, "res");
    static_cast<void>(ctx.builder.CreateRet(ctx.builder.CreateTrunc(res, i8, "res_i8")));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ---------------------------------------------------------------------------
// emitToStringFn — __aiml_code_tostring(i8* code) -> i8*
// Delegates to C runtime: char* aiml_code_tostring(void*)
// ---------------------------------------------------------------------------
static llvm::Function* emitToStringFn(CompilerContext& ctx) {
    if (auto* const f = ctx.module().getFunction("__aiml_code_tostring"); f != nullptr) { return f; }

    llvm::Type* const i8p = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();

    auto savedIP = ctx.builder.saveIP();

    auto* const ft = llvm::FunctionType::get(i8p, {i8p}, false);
    auto* fn = llvm::Function::Create(ft, llvm::Function::InternalLinkage,
                                      "__aiml_code_tostring", ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);

    auto* const entry = llvm::BasicBlock::Create(ctx.context, "entry", fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Function* const cFn = ctx.getFunction("aiml_code_tostring", i8p, {i8p});
    llvm::Value* const str    = ctx.builder.CreateCall(cFn, {fn->getArg(0)}, "str");
    static_cast<void>(ctx.builder.CreateRet(str));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ---------------------------------------------------------------------------
// emitSizeFn — __aiml_code_size(i8* code) -> i64
// Returns strlen(tostring(code)).
// ---------------------------------------------------------------------------
static llvm::Function* emitSizeFn(CompilerContext& ctx) {
    if (auto* const f = ctx.module().getFunction("__aiml_code_size"); f != nullptr) { return f; }

    llvm::Function* const toStringFn = emitToStringFn(ctx);

    llvm::Type* const i8p = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();
    llvm::Type* const i64 = llvm::Type::getInt64Ty(ctx.context);
    llvm::Type* const sz  = ctx.getSizeType();  // target-correct strlen return width

    auto savedIP = ctx.builder.saveIP();

    auto* const ft = llvm::FunctionType::get(i64, {i8p}, false);
    auto* fn = llvm::Function::Create(ft, llvm::Function::InternalLinkage,
                                      "__aiml_code_size", ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);

    auto* const entry = llvm::BasicBlock::Create(ctx.context, "entry", fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Value* const str        = ctx.builder.CreateCall(toStringFn, {fn->getArg(0)}, "str");
    llvm::Function* const strlenFn = ctx.getFunction("strlen", sz, {i8p});
    llvm::Value* const lenRaw     = ctx.builder.CreateCall(strlenFn, {str}, "len_raw");
    // strlen returns target's size_t (i32 on wasm32); widen to the function's
    // i64 return contract.
    llvm::Value* const len        = ctx.builder.CreateZExtOrTrunc(lenRaw, i64, "len");
    static_cast<void>(ctx.builder.CreateRet(len));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ---------------------------------------------------------------------------
// emitMergeFn — __aiml_code_merge(i8* a, i8* b) -> i8*
// Delegates to C runtime: void* aiml_code_merge(void*, void*)
// ---------------------------------------------------------------------------
static llvm::Function* emitMergeFn(CompilerContext& ctx) {
    if (auto* const f = ctx.module().getFunction("__aiml_code_merge"); f != nullptr) { return f; }

    llvm::Type* const i8p = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();

    auto savedIP = ctx.builder.saveIP();

    auto* const ft = llvm::FunctionType::get(i8p, {i8p, i8p}, false);
    auto* fn = llvm::Function::Create(ft, llvm::Function::InternalLinkage,
                                      "__aiml_code_merge", ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);

    auto* const entry = llvm::BasicBlock::Create(ctx.context, "entry", fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Function* const cFn    = ctx.getFunction("aiml_code_merge", i8p, {i8p, i8p});
    llvm::Value* const merged    = ctx.builder.CreateCall(cFn,
                                {fn->getArg(0), fn->getArg(1)}, "merged");
    static_cast<void>(ctx.builder.CreateRet(merged));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ---------------------------------------------------------------------------
// push_code — inline IR: load code_chunks ptr, push chunk string onto the list
// ---------------------------------------------------------------------------
void push_code(CompilerContext& ctx, llvm::Value* codePtr, llvm::Value* chunk) {
    llvm::Type*       const i8p    = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();
    llvm::StructType* const codeTy = getStructType(ctx);
    llvm::StructType* const listTy = ListImpl::getListStructType(ctx);

    llvm::Value* const typed   = ctx.builder.CreateBitCast(codePtr, codeTy->getPointerTo(), "pc_code");
    llvm::Value* const ccGEP   = ctx.builder.CreateStructGEP(codeTy, typed, static_cast<unsigned>(Field::CODE_CHUNKS), "cc_gep");
    llvm::Value* const listRaw = ctx.builder.CreateLoad(i8p, ccGEP, "cc_raw");
    llvm::Value* const listPtr = ctx.builder.CreateBitCast(listRaw, listTy->getPointerTo(), "cc_list");
    ListImpl::push(ctx, listPtr, chunk);
}

// ---------------------------------------------------------------------------
// push_data — inline IR: load data_chunks ptr, push chunk string onto the list
// ---------------------------------------------------------------------------
void push_data(CompilerContext& ctx, llvm::Value* codePtr, llvm::Value* chunk) {
    llvm::Type*       const i8p    = llvm::Type::getInt8Ty(ctx.context)->getPointerTo();
    llvm::StructType* const codeTy = getStructType(ctx);
    llvm::StructType* const listTy = ListImpl::getListStructType(ctx);

    llvm::Value* const typed   = ctx.builder.CreateBitCast(codePtr, codeTy->getPointerTo(), "pd_code");
    llvm::Value* const dcGEP   = ctx.builder.CreateStructGEP(codeTy, typed, static_cast<unsigned>(Field::DATA_CHUNKS), "dc_gep");
    llvm::Value* const listRaw = ctx.builder.CreateLoad(i8p, dcGEP, "dc_raw");
    llvm::Value* const listPtr = ctx.builder.CreateBitCast(listRaw, listTy->getPointerTo(), "dc_list");
    ListImpl::push(ctx, listPtr, chunk);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
llvm::Value* create(CompilerContext& ctx,
                    llvm::Value* id,
                    llvm::Value* start_call,
                    llvm::Value* code_chunks,
                    llvm::Value* data_chunks,
                    llvm::Value* new_context) {
    return ctx.builder.CreateCall(emitNewFn(ctx),
                                  {id, start_call, code_chunks, data_chunks, new_context},
                                  "code_new");
}

llvm::Value* exec(CompilerContext& ctx, llvm::Value* codePtr) {
    return ctx.builder.CreateCall(emitExecFn(ctx), {codePtr}, "code_exec");
}

llvm::Value* contains(CompilerContext& ctx, llvm::Value* codePtr, llvm::Value* name) {
    return ctx.builder.CreateCall(emitContainsFn(ctx), {codePtr, name}, "code_contains");
}

llvm::Value* size(CompilerContext& ctx, llvm::Value* codePtr) {
    return ctx.builder.CreateCall(emitSizeFn(ctx), {codePtr}, "code_size");
}

llvm::Value* toString(CompilerContext& ctx, llvm::Value* codePtr) {
    return ctx.builder.CreateCall(emitToStringFn(ctx), {codePtr}, "code_tostring");
}

llvm::Value* merge(CompilerContext& ctx, llvm::Value* aPtr, llvm::Value* bPtr) {
    return ctx.builder.CreateCall(emitMergeFn(ctx), {aPtr, bPtr}, "code_merge");
}

} // namespace CodeImpl
