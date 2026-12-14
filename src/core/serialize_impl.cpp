// serialize_impl.cpp — yyjson-based serialization for AIML
// Format:
//   Primitives / Enums  → plain string ("42", "true", "hello")
//   Structs/Classes     → {"__type":"T","f1":v1,...}
//   list<T>             → {"__type":"list<T>","values":[...]}
//   map<string:V>       → {"__type":"map<string:V>","entries":{"k":v,...}}
//   Nested fields       → fully recursive (struct-in-struct, list-in-struct, etc.)
//   ptr<T>              → handled by caller (auto-deref on serialize, auto-malloc on deser)
//   any/chan/lock/...   → caller must call isSerializable() and emit a compiler error
#include "../sys/float_types.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "serialize_impl.h"
#include "ast_nodes.h"
#include "string_utils.h"
#include "list_impl.h"
#include "map_impl.h"
#include <llvm/IR/IRBuilder.h>
#include <set>
#include <algorithm>
#include <cstddef>

namespace SerializeImpl {

// ─── tiny type predicates ─────────────────────────────────────────────────────
static bool isListType(const std::string& t){ return t.rfind("list<",0)==0 && t.back()=='>'; }
static bool isMapType (const std::string& t){ return t.rfind("map<",0)==0  && t.back()=='>'; }
static bool isPtrType (const std::string& t){ return t.rfind("ptr<",0)==0  && t.back()=='>'; }
static bool isRefType (const std::string& t){ return t.rfind("ref<",0)==0  && t.back()=='>'; }

static std::string listElem(const std::string& t){ return t.substr(5, t.size()-6); }
static std::string mapValTn(const std::string& t){
    std::string inner = t.substr(4, t.size()-5);
    const size_t sep = inner.find(':');
    return sep==std::string::npos ? "" : inner.substr(sep+1);
}
static std::string mapKeyTn(const std::string& t){
    std::string inner = t.substr(4, t.size()-5);
    const size_t sep = inner.find(':');
    return sep==std::string::npos ? "" : inner.substr(0, sep);
}
static std::string ptrInner(const std::string& t){ return t.substr(4, t.size()-5); }
static std::string refInner(const std::string& t){ return t.substr(4, t.size()-5); }

static bool isPrimitive(const std::string& t){
    static const std::set<std::string> P{
        "i8","u8","i16","u16","i32","u32","i64","u64","f32","f64","bool","string"};
    return P.count(t)>0;
}

// sanitize typeName for use as LLVM function name suffix
static std::string sanitize(std::string s){
    for(char& c:s) { if(c=='<'||c=='>'||c==':'||c==' ') { c='_'; } }
    return s;
}

// ─── LLVM type shorthands ─────────────────────────────────────────────────────
static llvm::Type* voidT(CompilerContext& c){ return llvm::Type::getVoidTy(c.context); }
static llvm::Type* i8T  (CompilerContext& c){ return llvm::Type::getInt8Ty(c.context); }
static llvm::Type* i32T (CompilerContext& c){ return llvm::Type::getInt32Ty(c.context); }
static llvm::Type* i64T (CompilerContext& c){ return llvm::Type::getInt64Ty(c.context); }
// Target-aware size_t: i64 on x86_64, i32 on wasm32. Use for libc-call args.
static llvm::Type* szT  (CompilerContext& c){ return c.getSizeType(); }
static llvm::Type* f32T (CompilerContext& c){ return llvm::Type::getFloatTy(c.context); }
static llvm::Type* f64T (CompilerContext& c){ return llvm::Type::getDoubleTy(c.context); }
static llvm::Type* ptrT (CompilerContext& c){ return llvm::PointerType::get(c.context,0); }
static llvm::Type* i8pT (CompilerContext& c){ return i8T(c)->getPointerTo(); }

// ─── lazy write-API declarations ──────────────────────────────────────────────
static llvm::Function* gJwNew    (CompilerContext& c){return c.getFunction("aiml_jw_new",    ptrT(c),{});}
static llvm::Function* gJwSetTyp (CompilerContext& c){return c.getFunction("aiml_jw_set_type",voidT(c),{ptrT(c),i8pT(c)});}
static llvm::Function* gJwSetI32 (CompilerContext& c){return c.getFunction("aiml_jw_set_i32",voidT(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJwSetI64 (CompilerContext& c){return c.getFunction("aiml_jw_set_i64",voidT(c),{ptrT(c),i8pT(c),i64T(c)});}
static llvm::Function* gJwSetF32 (CompilerContext& c){return c.getFunction("aiml_jw_set_f32",voidT(c),{ptrT(c),i8pT(c),f32T(c)});}
static llvm::Function* gJwSetF64 (CompilerContext& c){return c.getFunction("aiml_jw_set_f64",voidT(c),{ptrT(c),i8pT(c),f64T(c)});}
static llvm::Function* gJwSetBool(CompilerContext& c){return c.getFunction("aiml_jw_set_bool",voidT(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJwSetStr (CompilerContext& c){return c.getFunction("aiml_jw_set_str",voidT(c),{ptrT(c),i8pT(c),i8pT(c)});}
static llvm::Function* gJwArrBgn (CompilerContext& c){return c.getFunction("aiml_jw_arr_begin",voidT(c),{ptrT(c),i8pT(c)});}
static llvm::Function* gJwArrI32 (CompilerContext& c){return c.getFunction("aiml_jw_arr_i32",voidT(c),{ptrT(c),i32T(c)});}
static llvm::Function* gJwArrI64 (CompilerContext& c){return c.getFunction("aiml_jw_arr_i64",voidT(c),{ptrT(c),i64T(c)});}
static llvm::Function* gJwArrF32 (CompilerContext& c){return c.getFunction("aiml_jw_arr_f32",voidT(c),{ptrT(c),f32T(c)});}
static llvm::Function* gJwArrF64 (CompilerContext& c){return c.getFunction("aiml_jw_arr_f64",voidT(c),{ptrT(c),f64T(c)});}
static llvm::Function* gJwArrBool(CompilerContext& c){return c.getFunction("aiml_jw_arr_bool",voidT(c),{ptrT(c),i32T(c)});}
static llvm::Function* gJwArrStr (CompilerContext& c){return c.getFunction("aiml_jw_arr_str",voidT(c),{ptrT(c),i8pT(c)});}
static llvm::Function* gJwArrEnd (CompilerContext& c){return c.getFunction("aiml_jw_arr_end",voidT(c),{ptrT(c)});}
static llvm::Function* gJwObjBgn (CompilerContext& c){return c.getFunction("aiml_jw_obj_begin",voidT(c),{ptrT(c),i8pT(c)});}
static llvm::Function* gJwObjEnd (CompilerContext& c){return c.getFunction("aiml_jw_obj_end",voidT(c),{ptrT(c)});}
static llvm::Function* gJwMapI32 (CompilerContext& c){return c.getFunction("aiml_jw_map_i32",voidT(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJwMapI64 (CompilerContext& c){return c.getFunction("aiml_jw_map_i64",voidT(c),{ptrT(c),i8pT(c),i64T(c)});}
static llvm::Function* gJwMapF32 (CompilerContext& c){return c.getFunction("aiml_jw_map_f32",voidT(c),{ptrT(c),i8pT(c),f32T(c)});}
static llvm::Function* gJwMapF64 (CompilerContext& c){return c.getFunction("aiml_jw_map_f64",voidT(c),{ptrT(c),i8pT(c),f64T(c)});}
static llvm::Function* gJwMapStr (CompilerContext& c){return c.getFunction("aiml_jw_map_str",voidT(c),{ptrT(c),i8pT(c),i8pT(c)});}
static llvm::Function* gJwDone   (CompilerContext& c){return c.getFunction("aiml_jw_done",i8pT(c),{ptrT(c)});}
static llvm::Function* gJsonStyleFmt(CompilerContext& c){return c.getFunction("aiml_json_style_format",i8pT(c),{i8pT(c),i32T(c),i8pT(c),i8pT(c),i32T(c),i32T(c)});}

// ─── lazy read-API declarations ───────────────────────────────────────────────
static llvm::Function* gJrParse    (CompilerContext& c){return c.getFunction("aiml_jr_parse",ptrT(c),{i8pT(c)});}
static llvm::Function* gJrSub      (CompilerContext& c){return c.getFunction("aiml_jr_sub",ptrT(c),{ptrT(c),i8pT(c)});}
static llvm::Function* gJrFree     (CompilerContext& c){return c.getFunction("aiml_jr_free",voidT(c),{ptrT(c)});}
static llvm::Function* gJrArrLen   (CompilerContext& c){return c.getFunction("aiml_jr_arr_len",i32T(c),{ptrT(c),i8pT(c)});}
static llvm::Function* gJrArrI32   (CompilerContext& c){return c.getFunction("aiml_jr_arr_i32",i32T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrArrI64   (CompilerContext& c){return c.getFunction("aiml_jr_arr_i64",i64T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrArrF32   (CompilerContext& c){return c.getFunction("aiml_jr_arr_f32",f32T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrArrF64   (CompilerContext& c){return c.getFunction("aiml_jr_arr_f64",f64T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrArrBool  (CompilerContext& c){return c.getFunction("aiml_jr_arr_bool",i32T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrArrStr   (CompilerContext& c){return c.getFunction("aiml_jr_arr_str",i8pT(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrMapCount (CompilerContext& c){return c.getFunction("aiml_jr_map_count",i32T(c),{ptrT(c),i8pT(c)});}
static llvm::Function* gJrMapKey   (CompilerContext& c){return c.getFunction("aiml_jr_map_key",i8pT(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrMapValI32(CompilerContext& c){return c.getFunction("aiml_jr_map_val_i32",i32T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrMapValI64(CompilerContext& c){return c.getFunction("aiml_jr_map_val_i64",i64T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrMapValF32(CompilerContext& c){return c.getFunction("aiml_jr_map_val_f32",f32T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrMapValF64(CompilerContext& c){return c.getFunction("aiml_jr_map_val_f64",f64T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrMapValStr(CompilerContext& c){return c.getFunction("aiml_jr_map_val_str",i8pT(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrArrSub   (CompilerContext& c){return c.getFunction("aiml_jr_arr_sub",ptrT(c),{ptrT(c),i8pT(c),i32T(c)});}
// keyed scalars with the field's declared default (spec/29 §5.2d)
static llvm::Function* gJrI32d     (CompilerContext& c){return c.getFunction("aiml_jr_i32d",i32T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrI64d     (CompilerContext& c){return c.getFunction("aiml_jr_i64d",i64T(c),{ptrT(c),i8pT(c),i64T(c)});}
static llvm::Function* gJrF32d     (CompilerContext& c){return c.getFunction("aiml_jr_f32d",f32T(c),{ptrT(c),i8pT(c),f32T(c)});}
static llvm::Function* gJrF64d     (CompilerContext& c){return c.getFunction("aiml_jr_f64d",f64T(c),{ptrT(c),i8pT(c),f64T(c)});}
static llvm::Function* gJrBoold    (CompilerContext& c){return c.getFunction("aiml_jr_boold",i32T(c),{ptrT(c),i8pT(c),i32T(c)});}
static llvm::Function* gJrStrd     (CompilerContext& c){return c.getFunction("aiml_jr_strd",i8pT(c),{ptrT(c),i8pT(c),i8pT(c)});}
static llvm::Function* gJwArrObjBgn(CompilerContext& c){return c.getFunction("aiml_jw_arr_obj_begin",voidT(c),{ptrT(c)});}
static llvm::Function* gJwArrObjEnd(CompilerContext& c){return c.getFunction("aiml_jw_arr_obj_end",voidT(c),{ptrT(c)});}
static llvm::Function* gJwArrArrBgn(CompilerContext& c){return c.getFunction("aiml_jw_arr_arr_begin",voidT(c),{ptrT(c)});}
static llvm::Function* gJwArrArrEnd(CompilerContext& c){return c.getFunction("aiml_jw_arr_arr_end",voidT(c),{ptrT(c)});}
static llvm::Function* gJrValLen   (CompilerContext& c){return c.getFunction("aiml_jr_val_len",i32T(c),{ptrT(c)});}
static llvm::Function* gJrValI32   (CompilerContext& c){return c.getFunction("aiml_jr_val_i32",i32T(c),{ptrT(c),i32T(c)});}
static llvm::Function* gJrValI64   (CompilerContext& c){return c.getFunction("aiml_jr_val_i64",i64T(c),{ptrT(c),i32T(c)});}
static llvm::Function* gJrValF32   (CompilerContext& c){return c.getFunction("aiml_jr_val_f32",f32T(c),{ptrT(c),i32T(c)});}
static llvm::Function* gJrValF64   (CompilerContext& c){return c.getFunction("aiml_jr_val_f64",f64T(c),{ptrT(c),i32T(c)});}
static llvm::Function* gJrValBool  (CompilerContext& c){return c.getFunction("aiml_jr_val_bool",i32T(c),{ptrT(c),i32T(c)});}
static llvm::Function* gJrValStr   (CompilerContext& c){return c.getFunction("aiml_jr_val_str",i8pT(c),{ptrT(c),i32T(c)});}
static llvm::Function* gJrValSub   (CompilerContext& c){return c.getFunction("aiml_jr_val_sub",ptrT(c),{ptrT(c),i32T(c)});}

// ─── sorted members helper ────────────────────────────────────────────────────
using MemberList = std::vector<std::pair<std::string, CompilerContext::StructMember>>;
static MemberList sortedMembers(CompilerContext& ctx, const std::string& typeName){
    MemberList r;
    if(ctx.classes.count(typeName) == 0) { return r; }
    for(auto& [n,m]:ctx.classes[typeName].members) { r.emplace_back(n,m); }
    std::sort(r.begin(),r.end(),[](auto& a,auto& b){return a.second.index<b.second.index;});
    return r;
}

// ─── forward declarations ─────────────────────────────────────────────────────
static void emitWriteField(CompilerContext& ctx, llvm::Value* writer,
                           llvm::Value* structPtr, llvm::StructType* structLLVMTy,
                           const std::string& fname, const CompilerContext::StructMember& fm);
static void emitWriteStructFields(CompilerContext& ctx, llvm::Value* writer,
                                  llvm::Value* structPtr, const std::string& typeName);
static llvm::Value* memv3LoadContainerHandleOrEmpty(CompilerContext& ctx, llvm::Value* fp,
                                                    llvm::Type* structTy);
static void emitWriteListElementsIntoWriter(CompilerContext& ctx, llvm::Value* writer,
                                             llvm::Value* dp, llvm::Value* sz,
                                             const std::string& elemTn,
                                             llvm::Function* parentFn,
                                             const std::string& lbl);
static void emitReadValListElements(CompilerContext& ctx, llvm::Value* subReader,
                                     llvm::Value* listAlloca, const std::string& elemTn,
                                     llvm::Function* parentFn, const std::string& lbl);
static void emitDeserStructFields(CompilerContext& ctx, llvm::Value* reader,
                                  llvm::Value* structPtr, const std::string& typeName,
                                  llvm::Function* parentFn);
// spec/78 §6: union (de)serialization helpers (defined below isSerializable's
// neighbours; forward-declared here because the struct field writer/reader call them).
static void emitWriteUnionBody(CompilerContext& ctx, llvm::Value* writer,
                               llvm::Value* boxPtr, const std::string& unionName);
static llvm::Value* emitReadUnionFromReader(CompilerContext& ctx, llvm::Value* reader,
                                            const std::string& unionName, llvm::Function* pfn);

// If `tn` is a (ptr/ref/shared) handle to a union, return the union's name; else "".
// A union value is always a pointer to its heap box (spec/78 §1), so a union-typed
// field is one of ptr<U>/ref<U>/shared<U>.
static std::string unionInnerOf(CompilerContext& ctx, const std::string& tn){
    std::string u = tn;
    if(isPtrType(u)) { u = ptrInner(u); }
    else if(isRefType(u)) { u = refInner(u); }
    else if(u.rfind("shared<",0)==0 && !u.empty() && u.back()=='>') { u = u.substr(7,u.size()-8); }
    else { /* a bare union name is also accepted */ }
    return ctx.isUnionType(u) ? u : std::string();
}

// spec/61 §5.7: the stride of a list/map/buffer ELEMENT. A nested CONTAINER element
// (list<list<T>>, list<map<…>>, list<buffer>) is a refcounted HANDLE → pointer stride
// (8B), matching serFieldSubtree/serBuildSubtree (elem_size = pointer size) so deser,
// encode and free agree. A non-container element keeps its natural LLVM type stride.
static llvm::Type* listElemStrideTy(CompilerContext& ctx, const std::string& elemTn){
    if(ctx.memV3 && ctx.isMemV3ContainerHandle(elemTn)) { return ptrT(ctx); }
    return ctx.getLLVMType(elemTn);
}

// ─── emitWriteListElementsIntoWriter ─────────────────────────────────────────
// Writes dp[0..sz-1] of type elemTn into writer. Recursive: handles
// list<Struct>, list<list<T>>, and scalar elements at any nesting depth.
static void emitWriteListElementsIntoWriter(CompilerContext& ctx, llvm::Value* writer,
                                             llvm::Value* dp, llvm::Value* sz,
                                             const std::string& elemTn,
                                             llvm::Function* parentFn,
                                             const std::string& lbl)
{
    // AIML v2: a list<Model> whose element is a refcount-model stores %M* references (pointer
    // stride 8), NOT inline structs — walk it with pointer stride and deref each element, exactly
    // like list<ptr<T>>. Without this the GEP strides by sizeof(Model) and reads garbage → crash.
    const bool elemIsRefModel = ctx.isRefcountModel(elemTn);
    // §5.7: a nested container element is a HANDLE pointer (ptr stride) — matches deser+free.
    const bool elemIsHandle = ctx.memV3 && ctx.isMemV3ContainerHandle(elemTn);
    llvm::Type* const elemTy = (elemIsRefModel || elemIsHandle) ? ptrT(ctx) : ctx.getLLVMType(elemTn);
    auto* const ph = ctx.builder.GetInsertBlock();
    auto* const lc = llvm::BasicBlock::Create(ctx.context, lbl+"_lc", parentFn);
    auto* const lb = llvm::BasicBlock::Create(ctx.context, lbl+"_lb", parentFn);
    auto* const le = llvm::BasicBlock::Create(ctx.context, lbl+"_le", parentFn);
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(lc);
    llvm::PHINode* idx = ctx.builder.CreatePHI(i32T(ctx), 2, lbl+"_i");
    idx->addIncoming(ctx.builder.getInt32(0), ph);
    static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(idx, sz), lb, le));
    ctx.builder.SetInsertPoint(lb);
    llvm::Value* const ep = ctx.builder.CreateGEP(elemTy, dp, idx, lbl+"_ep");

    if(elemIsRefModel && ctx.classes.count(elemTn) != 0U && ctx.classes[elemTn].type != nullptr) {
        // v2: element slot holds a %M* → load it, null→{}, else serialize the pointee's fields.
        llvm::Value* const rp = ctx.builder.CreateLoad(ptrT(ctx), ep, lbl+"_mrp");
        auto* const okBB = llvm::BasicBlock::Create(ctx.context, lbl+"_mok", parentFn);
        auto* const dnBB = llvm::BasicBlock::Create(ctx.context, lbl+"_mdn", parentFn);
        auto* const emBB = llvm::BasicBlock::Create(ctx.context, lbl+"_mem", parentFn);
        static_cast<void>(ctx.builder.CreateCondBr(
            ctx.builder.CreateICmpNE(rp, llvm::Constant::getNullValue(ptrT(ctx))), okBB, emBB));
        ctx.builder.SetInsertPoint(okBB);
        static_cast<void>(ctx.builder.CreateCall(gJwArrObjBgn(ctx), {writer}));
        emitWriteStructFields(ctx, writer, rp, elemTn);
        static_cast<void>(ctx.builder.CreateCall(gJwArrObjEnd(ctx), {writer}));
        static_cast<void>(ctx.builder.CreateBr(dnBB));
        ctx.builder.SetInsertPoint(emBB);
        static_cast<void>(ctx.builder.CreateCall(gJwArrObjBgn(ctx), {writer}));
        static_cast<void>(ctx.builder.CreateCall(gJwArrObjEnd(ctx), {writer}));
        static_cast<void>(ctx.builder.CreateBr(dnBB));
        ctx.builder.SetInsertPoint(dnBB);
    } else if(ctx.classes.count(elemTn) != 0 && ctx.classes[elemTn].type != nullptr) {
        static_cast<void>(ctx.builder.CreateCall(gJwArrObjBgn(ctx), {writer}));
        emitWriteStructFields(ctx, writer, ep, elemTn);
        static_cast<void>(ctx.builder.CreateCall(gJwArrObjEnd(ctx), {writer}));
    } else if(isRefType(elemTn) || isPtrType(elemTn)) {
        // list<ref<T>> / list<ptr<T>>: slot holds a pointer to a heap-allocated T.
        // Load the pointer, null-check, then inline-serialize T's fields.
        // Null elements become {} (empty object) — picked up as zero-struct on read.
        std::string innerTn = isRefType(elemTn) ? refInner(elemTn) : ptrInner(elemTn);
        if(ctx.classes.count(innerTn) != 0 && ctx.classes[innerTn].type != nullptr){
            llvm::Value* const rp = ctx.builder.CreateLoad(ptrT(ctx), ep, lbl+"_rp");
            auto* const okBB = llvm::BasicBlock::Create(ctx.context, lbl+"_rok", parentFn);
            auto* const dnBB = llvm::BasicBlock::Create(ctx.context, lbl+"_rdn", parentFn);
            auto* const emBB = llvm::BasicBlock::Create(ctx.context, lbl+"_rem", parentFn);
            static_cast<void>(ctx.builder.CreateCondBr(
                ctx.builder.CreateICmpNE(rp, llvm::Constant::getNullValue(ptrT(ctx))),
                okBB, emBB));
            ctx.builder.SetInsertPoint(okBB);
            static_cast<void>(ctx.builder.CreateCall(gJwArrObjBgn(ctx), {writer}));
            emitWriteStructFields(ctx, writer, rp, innerTn);
            static_cast<void>(ctx.builder.CreateCall(gJwArrObjEnd(ctx), {writer}));
            static_cast<void>(ctx.builder.CreateBr(dnBB));
            ctx.builder.SetInsertPoint(emBB);
            static_cast<void>(ctx.builder.CreateCall(gJwArrObjBgn(ctx), {writer}));
            static_cast<void>(ctx.builder.CreateCall(gJwArrObjEnd(ctx), {writer}));
            static_cast<void>(ctx.builder.CreateBr(dnBB));
            ctx.builder.SetInsertPoint(dnBB);
        }
    } else if(isListType(elemTn)) {
        llvm::Type* const innerListTy = ctx.getLLVMType(elemTn);
        std::string innerElemTn = listElem(elemTn);
        // spec/61 §5.7: a nested list element is a refcounted HANDLE (ep is a pointer slot, ptr stride
        // above). Load the handle — which points AT the {size,cap,data} struct — then read size/data
        // from it. Deser (aiml_list_handle_new) and free (LIST_PTR) use the same handle layout. A null
        // handle (never produced today, but defensive) emits an empty inner array.
        llvm::Value* hbase = ep;
        if(elemIsHandle){
            hbase = ctx.builder.CreateLoad(ptrT(ctx), ep, "inner_conh");
            auto* const okBB = llvm::BasicBlock::Create(ctx.context, lbl+"_ihok", parentFn);
            auto* const emBB = llvm::BasicBlock::Create(ctx.context, lbl+"_ihem", parentFn);
            auto* const dnBB = llvm::BasicBlock::Create(ctx.context, lbl+"_ihdn", parentFn);
            static_cast<void>(ctx.builder.CreateCondBr(
                ctx.builder.CreateICmpNE(hbase, llvm::Constant::getNullValue(ptrT(ctx))), okBB, emBB));
            ctx.builder.SetInsertPoint(okBB);
            llvm::Value* const isg = ctx.builder.CreateStructGEP(innerListTy, hbase, 0, "isg");
            llvm::Value* const isz = ctx.builder.CreateLoad(i32T(ctx), isg, "isz");
            llvm::Value* const idg = ctx.builder.CreateStructGEP(innerListTy, hbase, 2, "idg");
            llvm::Value* const idp = ctx.builder.CreateLoad(ptrT(ctx), idg, "idp");
            static_cast<void>(ctx.builder.CreateCall(gJwArrArrBgn(ctx), {writer}));
            emitWriteListElementsIntoWriter(ctx, writer, idp, isz, innerElemTn, parentFn, lbl+"i");
            static_cast<void>(ctx.builder.CreateCall(gJwArrArrEnd(ctx), {writer}));
            static_cast<void>(ctx.builder.CreateBr(dnBB));
            ctx.builder.SetInsertPoint(emBB);
            static_cast<void>(ctx.builder.CreateCall(gJwArrArrBgn(ctx), {writer}));
            static_cast<void>(ctx.builder.CreateCall(gJwArrArrEnd(ctx), {writer}));
            static_cast<void>(ctx.builder.CreateBr(dnBB));
            ctx.builder.SetInsertPoint(dnBB);
        } else {
            llvm::Value* const isg = ctx.builder.CreateStructGEP(innerListTy, hbase, 0, "isg");
            llvm::Value* const isz = ctx.builder.CreateLoad(i32T(ctx), isg, "isz");
            llvm::Value* const idg = ctx.builder.CreateStructGEP(innerListTy, hbase, 2, "idg");
            llvm::Value* const idp = ctx.builder.CreateLoad(ptrT(ctx), idg, "idp");
            static_cast<void>(ctx.builder.CreateCall(gJwArrArrBgn(ctx), {writer}));
            emitWriteListElementsIntoWriter(ctx, writer, idp, isz, innerElemTn, parentFn, lbl+"i");
            static_cast<void>(ctx.builder.CreateCall(gJwArrArrEnd(ctx), {writer}));
        }
    } else if(elemTn=="string") {
        static_cast<void>(ctx.builder.CreateCall(gJwArrStr(ctx),
            {writer, ctx.builder.CreateLoad(i8pT(ctx), ep, "sv")}));
    } else if(elemTn=="i64"||elemTn=="u64") {
        static_cast<void>(ctx.builder.CreateCall(gJwArrI64(ctx),
            {writer, ctx.builder.CreateLoad(i64T(ctx), ep, "ev")}));
    } else if(elemTn=="f32") {
        static_cast<void>(ctx.builder.CreateCall(gJwArrF32(ctx),
            {writer, ctx.builder.CreateLoad(f32T(ctx), ep, "ev")}));
    } else if(elemTn=="f64") {
        static_cast<void>(ctx.builder.CreateCall(gJwArrF64(ctx),
            {writer, ctx.builder.CreateLoad(f64T(ctx), ep, "ev")}));
    } else if(elemTn=="bool") {
        llvm::Value* const ev = ctx.builder.CreateLoad(i8T(ctx), ep, "ev");
        static_cast<void>(ctx.builder.CreateCall(gJwArrBool(ctx),
            {writer, ctx.builder.CreateZExt(ev, i32T(ctx))}));
    } else {
        static_cast<void>(ctx.builder.CreateCall(gJwArrI32(ctx),
            {writer, ctx.builder.CreateLoad(i32T(ctx), ep, "ev")}));
    }
    llvm::Value* const ni = ctx.builder.CreateAdd(idx, ctx.builder.getInt32(1), "ni");
    idx->addIncoming(ni, ctx.builder.GetInsertBlock());
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(le);
}

// ─── inline struct-field writer ───────────────────────────────────────────────
// Emits IR (into current insert point) that writes all fields of typeName
// from structPtr into the already-open yyjson writer object.
static void emitWriteStructFields(CompilerContext& ctx, llvm::Value* writer,
                                  llvm::Value* structPtr, const std::string& typeName){
    if(ctx.classes.count(typeName) == 0) { return; }
    llvm::StructType* const st = ctx.classes[typeName].type;
    if(st == nullptr) { return; }
    for(auto& [fn,fm]: sortedMembers(ctx, typeName)) {
        emitWriteField(ctx, writer, structPtr, st, fn, fm);
    }
}

// spec/61 §5 (memV3): a container FIELD holds a handle POINTER. Load it so callers can GEP the
// {size,cap,data}/map struct. A null handle (a bare `new Model` never initialised the field) is
// replaced by a pointer into a zeroed region so the size/data reads yield 0/null (empty), never a
// load from null. `fp` is &field (the pointer slot); returns a pointer to the live struct.
static llvm::Value* memv3LoadContainerHandleOrEmpty(CompilerContext& ctx, llvm::Value* fp,
                                                    llvm::Type* /*structTy*/){
    auto* const ptr = ptrT(ctx);
    llvm::Value* const h = ctx.builder.CreateLoad(ptr, fp, "conh");
    const char* const gname = "__aiml_container_zero64";
    llvm::GlobalVariable* zg = ctx.module().getGlobalVariable(gname);
    if(zg == nullptr){
        llvm::ArrayType* const at = llvm::ArrayType::get(i8T(ctx), 64);
        zg = new llvm::GlobalVariable(ctx.module(), at, /*const=*/true,
            llvm::GlobalValue::PrivateLinkage, llvm::ConstantAggregateZero::get(at), gname);
    }
    llvm::Value* const isn = ctx.builder.CreateICmpEQ(h, llvm::Constant::getNullValue(ptr), "conh_null");
    return ctx.builder.CreateSelect(isn, static_cast<llvm::Value*>(zg), h, "conh_safe");
}

static void emitWriteField(CompilerContext& ctx, llvm::Value* writer,
                           llvm::Value* structPtr, llvm::StructType* structLLVMTy,
                           const std::string& fname,
                           const CompilerContext::StructMember& fm){
    // spec/15: to the outside the alias counts, inside the field name.
    const std::string& fkeyName = fm.alias.empty() ? fname : fm.alias;
    llvm::Value* const fkey = ctx.builder.CreateGlobalString(fkeyName, "fk_"+fname);
    std::string tn = fm.typeName;

    // ── list field ────────────────────────────────────────────────────────────
    if(isListType(tn)){
        std::string elemTn = listElem(tn);
        llvm::Type* const listTy = ctx.getLLVMType(tn);
        llvm::Value* fp = ctx.builder.CreateStructGEP(structLLVMTy,structPtr,fm.index,"lfp");
        // spec/61 §5 (memV3): a list FIELD is a handle POINTER, not an inline {size,cap,data} struct.
        // Load the handle to reach the struct — else the handle-pointer bytes are misread as
        // size/data → garbage length → the element loop walks arbitrary memory (nondeterministic UAF
        // in serialize of any model with a list field, test_serialize_struct). A null handle (never
        // produced by decode/decl, but possible for a bare `new Model`) → substitute an empty list.
        if(ctx.memV3 && ctx.isMemV3ContainerHandle(tn)) {
            fp = memv3LoadContainerHandleOrEmpty(ctx, fp, listTy);
        }
        llvm::Value* const sg = ctx.builder.CreateStructGEP(listTy,fp,0,"lsg");
        llvm::Value* const sz = ctx.builder.CreateLoad(i32T(ctx),sg,"lsz");
        llvm::Value* const dg = ctx.builder.CreateStructGEP(listTy,fp,2,"ldg");
        llvm::Value* const dp = ctx.builder.CreateLoad(ptrT(ctx),dg,"ldp");
        static_cast<void>(ctx.builder.CreateCall(gJwArrBgn(ctx),{writer,fkey}));
        llvm::Function* const pfn = ctx.builder.GetInsertBlock()->getParent();
        emitWriteListElementsIntoWriter(ctx,writer,dp,sz,elemTn,pfn,fname+"_el");
        static_cast<void>(ctx.builder.CreateCall(gJwArrEnd(ctx),{writer}));
        return;
    }

    // ── map field ─────────────────────────────────────────────────────────────
    if(isMapType(tn)){
        std::string keyTn = mapKeyTn(tn);
        std::string valTn = mapValTn(tn);
        const bool intKey = (keyTn != "string");  // enum/integer key: stored as i32 in key array
        llvm::Type* const mapTy = ctx.getLLVMType(tn);
        llvm::Value* fp   = ctx.builder.CreateStructGEP(structLLVMTy,structPtr,fm.index,"mfp");
        // memV3: map FIELD is a handle pointer (see the list case) → load before GEP.
        if(ctx.memV3 && ctx.isMemV3ContainerHandle(tn)) {
            fp = memv3LoadContainerHandleOrEmpty(ctx, fp, mapTy);
        }
        // Counted densely via `size` (index 0), not via `capacity`:
        // see the note on emitSerializeMap.
        llvm::Value* const cg   = ctx.builder.CreateStructGEP(mapTy,fp,0,"msg");
        llvm::Value* const cap  = ctx.builder.CreateLoad(i32T(ctx),cg,"msize");
        llvm::Value* const kg   = ctx.builder.CreateStructGEP(mapTy,fp,3,"mkg");
        llvm::Value* const kp   = ctx.builder.CreateLoad(ptrT(ctx),kg,"mkeys");
        llvm::Value* const vg   = ctx.builder.CreateStructGEP(mapTy,fp,4,"mvg");
        llvm::Value* const vp   = ctx.builder.CreateLoad(ptrT(ctx),vg,"mvals");
        static_cast<void>(ctx.builder.CreateCall(gJwObjBgn(ctx),{writer,fkey}));

        llvm::Function* const pfn = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const ph  = ctx.builder.GetInsertBlock();
        llvm::BasicBlock* const lc  = llvm::BasicBlock::Create(ctx.context,fname+"_mlc",pfn);
        llvm::BasicBlock* const lb  = llvm::BasicBlock::Create(ctx.context,fname+"_mlb",pfn);
        llvm::BasicBlock* const we  = llvm::BasicBlock::Create(ctx.context,fname+"_mwe",pfn);
        llvm::BasicBlock* const se  = llvm::BasicBlock::Create(ctx.context,fname+"_mse",pfn);
        llvm::BasicBlock* const le  = llvm::BasicBlock::Create(ctx.context,fname+"_mle",pfn);
        static_cast<void>(ctx.builder.CreateBr(lc));
        ctx.builder.SetInsertPoint(lc);
        llvm::PHINode* idx = ctx.builder.CreatePHI(i32T(ctx),2,"mli");
        idx->addIncoming(ctx.builder.getInt32(0),ph);
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(idx,cap),lb,le));
        ctx.builder.SetInsertPoint(lb);
        static_cast<void>(ctx.builder.CreateBr(we));     // every slot < size is occupied
        ctx.builder.SetInsertPoint(we);
        llvm::Value* ks = nullptr;
        if(intKey){
            // enum/integer key: key array stores i32 values → convert to string for JSON
            llvm::Value* const kep = ctx.builder.CreateGEP(i32T(ctx),kp,idx,"kep");
            llvm::Value* const kv  = ctx.builder.CreateLoad(i32T(ctx),kep,"kv");
            ks = StringUtils::intToString(ctx, kv);
        } else {
            llvm::Value* const kep = ctx.builder.CreateGEP(i8pT(ctx),kp,idx,"kep");
            ks = ctx.builder.CreateLoad(i8pT(ctx),kep,"ks");
        }
        if(valTn=="string"){
            llvm::Value* const vep=ctx.builder.CreateGEP(i8pT(ctx),vp,idx,"vep");
            llvm::Value* const vs =ctx.builder.CreateLoad(i8pT(ctx),vep,"vs");
            static_cast<void>(ctx.builder.CreateCall(gJwMapStr(ctx),{writer,ks,vs}));
        } else if(valTn=="i64"||valTn=="u64"){
            llvm::Value* const vep=ctx.builder.CreateGEP(i64T(ctx),vp,idx,"vep");
            llvm::Value* const vv =ctx.builder.CreateLoad(i64T(ctx),vep,"vv");
            static_cast<void>(ctx.builder.CreateCall(gJwMapI64(ctx),{writer,ks,vv}));
        } else if(valTn=="f32"){
            llvm::Value* const vep=ctx.builder.CreateGEP(f32T(ctx),vp,idx,"vep");
            llvm::Value* const vv =ctx.builder.CreateLoad(f32T(ctx),vep,"vv");
            static_cast<void>(ctx.builder.CreateCall(gJwMapF32(ctx),{writer,ks,vv}));
        } else if(valTn=="f64"){
            llvm::Value* const vep=ctx.builder.CreateGEP(f64T(ctx),vp,idx,"vep");
            llvm::Value* const vv =ctx.builder.CreateLoad(f64T(ctx),vep,"vv");
            static_cast<void>(ctx.builder.CreateCall(gJwMapF64(ctx),{writer,ks,vv}));
        } else {
            llvm::Value* const vep=ctx.builder.CreateGEP(i32T(ctx),vp,idx,"vep");
            llvm::Value* const vv =ctx.builder.CreateLoad(i32T(ctx),vep,"vv");
            static_cast<void>(ctx.builder.CreateCall(gJwMapI32(ctx),{writer,ks,vv}));
        }
        static_cast<void>(ctx.builder.CreateBr(se));
        ctx.builder.SetInsertPoint(se);
        llvm::Value* const ni=ctx.builder.CreateAdd(idx,ctx.builder.getInt32(1),"mni");
        idx->addIncoming(ni,se);
        static_cast<void>(ctx.builder.CreateBr(lc));
        ctx.builder.SetInsertPoint(le);
        static_cast<void>(ctx.builder.CreateCall(gJwObjEnd(ctx),{writer}));
        return;
    }

    // ── nested struct field ───────────────────────────────────────────────────
    if(ctx.classes.count(tn) != 0 && ctx.classes[tn].type != nullptr){
        llvm::Value* const fp = ctx.builder.CreateStructGEP(structLLVMTy,structPtr,fm.index,"sfp");
        static_cast<void>(ctx.builder.CreateCall(gJwObjBgn(ctx),{writer,fkey}));
        emitWriteStructFields(ctx,writer,fp,tn);
        static_cast<void>(ctx.builder.CreateCall(gJwObjEnd(ctx),{writer}));
        return;
    }

    // ── union field (spec/78 §6) ──────────────────────────────────────────────
    // The field slot holds a ptr to the heap box { tag, payload }.  Write the
    // active variant inline as {"__type":"Variant", …fields}; a null box (the
    // field was never set) is omitted so deserialize leaves it null (round-trips).
    if(const std::string un = unionInnerOf(ctx, tn); !un.empty()){
        llvm::Value* const fp = ctx.builder.CreateStructGEP(structLLVMTy,structPtr,fm.index,"ufp");
        llvm::Value* const boxPtr = ctx.builder.CreateLoad(ptrT(ctx), fp, "ubox");
        llvm::Function* const pfn = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const wBB = llvm::BasicBlock::Create(ctx.context, fname+"_uw", pfn);
        llvm::BasicBlock* const cBB = llvm::BasicBlock::Create(ctx.context, fname+"_uc", pfn);
        llvm::Value* const isNull = ctx.builder.CreateICmpEQ(boxPtr, llvm::Constant::getNullValue(ptrT(ctx)), "unull");
        static_cast<void>(ctx.builder.CreateCondBr(isNull, cBB, wBB));
        ctx.builder.SetInsertPoint(wBB);
        static_cast<void>(ctx.builder.CreateCall(gJwObjBgn(ctx),{writer,fkey}));
        emitWriteUnionBody(ctx, writer, boxPtr, un);
        static_cast<void>(ctx.builder.CreateCall(gJwObjEnd(ctx),{writer}));
        static_cast<void>(ctx.builder.CreateBr(cBB));
        ctx.builder.SetInsertPoint(cBB);
        return;
    }

    // ── scalar field ──────────────────────────────────────────────────────────
    llvm::Value* const fp = ctx.builder.CreateStructGEP(structLLVMTy,structPtr,fm.index,"fp");
    if(tn=="string"||tn=="path"){   // spec/42: a path serialises as its text
        llvm::Value* const v=ctx.builder.CreateLoad(i8pT(ctx),fp,"sv");
        static_cast<void>(ctx.builder.CreateCall(gJwSetStr(ctx),{writer,fkey,v}));
    } else if(tn=="i64"||tn=="u64"){
        llvm::Value* const v=ctx.builder.CreateLoad(i64T(ctx),fp,"v");
        static_cast<void>(ctx.builder.CreateCall(gJwSetI64(ctx),{writer,fkey,v}));
    } else if(tn=="f32"){
        llvm::Value* const v=ctx.builder.CreateLoad(f32T(ctx),fp,"v");
        static_cast<void>(ctx.builder.CreateCall(gJwSetF32(ctx),{writer,fkey,v}));
    } else if(tn=="f64"){
        llvm::Value* const v=ctx.builder.CreateLoad(f64T(ctx),fp,"v");
        static_cast<void>(ctx.builder.CreateCall(gJwSetF64(ctx),{writer,fkey,v}));
    } else if(tn=="bool"){
        llvm::Value* const v=ctx.builder.CreateLoad(i8T(ctx),fp,"v");
        llvm::Value* const v32=ctx.builder.CreateZExt(v,i32T(ctx));
        static_cast<void>(ctx.builder.CreateCall(gJwSetBool(ctx),{writer,fkey,v32}));
    } else {
        // i32/u32/i16/u16/i8/u8/enum → cast to i32
        llvm::Type* const fty = fm.type != nullptr ? fm.type : i32T(ctx);
        llvm::Value* v=ctx.builder.CreateLoad(fty,fp,"v");
        if(!v->getType()->isIntegerTy(32)) {
            v=ctx.builder.CreateIntCast(v,i32T(ctx),true,"vc");
        }
        static_cast<void>(ctx.builder.CreateCall(gJwSetI32(ctx),{writer,fkey,v}));
    }
}

// ─── emitSerializeStruct ──────────────────────────────────────────────────────
// Emits IR function: __aiml_ser_TYPENAME(ptr structPtr) -> ptr (i8* JSON string)
static llvm::Function* emitSerializeStruct(CompilerContext& ctx,
                                           const std::string& typeName){
    std::string fnName = "__aiml_ser_"+typeName;
    if(auto* const f=ctx.module().getFunction(fnName); f != nullptr) { return f; }
    if(ctx.classes.count(typeName) == 0) { return nullptr; }
    llvm::StructType* const st = ctx.classes[typeName].type;
    if(st == nullptr) { return nullptr; }

    auto savedIP = ctx.builder.saveIP();
    auto* const ft = llvm::FunctionType::get(i8pT(ctx),{ptrT(ctx)},false);
    auto* fn = llvm::Function::Create(ft,llvm::Function::InternalLinkage,fnName,ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->setName("sp");
    auto* const entry = llvm::BasicBlock::Create(ctx.context,"entry",fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Value* const writer = ctx.builder.CreateCall(gJwNew(ctx),{},"w");
    static_cast<void>(ctx.builder.CreateCall(gJwSetTyp(ctx),{writer,ctx.builder.CreateGlobalString(typeName,"tn")}));
    emitWriteStructFields(ctx,writer,fn->getArg(0),typeName);
    llvm::Value* const result = ctx.builder.CreateCall(gJwDone(ctx),{writer},"json");
    static_cast<void>(ctx.builder.CreateRet(result));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ─── emitSerializeList ────────────────────────────────────────────────────────
static llvm::Function* emitSerializeList(CompilerContext& ctx,
                                         const std::string& listTn){
    std::string fnName = "__aiml_ser_"+sanitize(listTn);
    if(auto* const f=ctx.module().getFunction(fnName); f != nullptr) { return f; }
    std::string elemTn = listElem(listTn);
    static_cast<void>(ctx.getLLVMType(elemTn));
    llvm::Type* const listTy = ctx.getLLVMType(listTn);

    auto savedIP = ctx.builder.saveIP();
    auto* const ft = llvm::FunctionType::get(i8pT(ctx),{ptrT(ctx)},false);
    auto* fn = llvm::Function::Create(ft,llvm::Function::InternalLinkage,fnName,ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->setName("lp");
    auto* const entry = llvm::BasicBlock::Create(ctx.context,"entry",fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Value* const writer = ctx.builder.CreateCall(gJwNew(ctx),{},"w");
    static_cast<void>(ctx.builder.CreateCall(gJwSetTyp(ctx),{writer,ctx.builder.CreateGlobalString(listTn,"tn")}));

    llvm::Value* const sg  = ctx.builder.CreateStructGEP(listTy,fn->getArg(0),0,"sg");
    llvm::Value* const sz  = ctx.builder.CreateLoad(i32T(ctx),sg,"sz");
    llvm::Value* const dg  = ctx.builder.CreateStructGEP(listTy,fn->getArg(0),2,"dg");
    llvm::Value* const dp  = ctx.builder.CreateLoad(ptrT(ctx),dg,"dp");
    llvm::Value* const vk  = ctx.builder.CreateGlobalString("values","vk");
    static_cast<void>(ctx.builder.CreateCall(gJwArrBgn(ctx),{writer,vk}));
    emitWriteListElementsIntoWriter(ctx, writer, dp, sz, elemTn, fn, "sl_el");
    static_cast<void>(ctx.builder.CreateCall(gJwArrEnd(ctx),{writer}));
    llvm::Value* const result=ctx.builder.CreateCall(gJwDone(ctx),{writer},"json");
    static_cast<void>(ctx.builder.CreateRet(result));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ─── emitSerializeMap ─────────────────────────────────────────────────────────
// spec/29 lines 109/112: a map is written WITH its entries.  Until
// 2026-10-18 every map wrote `{}` — the writer ran over `capacity` and
// only let through slots whose `occupied` byte was set.  But `MapImpl::put`
// NEVER sets this byte: the map is DENSE (entries 0..size-1, `get`,
// `len` and `remove` compute the same way, `remove` shifts down via memmove).  The
// occupied field was never written by any writer — the serializer was its
// only reader.  Found on the OCI converter (cosmos doc/spec/110 §110.25), where
// `annotations` silently stayed empty: silent data loss, nothing crashed.
static llvm::Function* emitSerializeMap(CompilerContext& ctx,
                                        const std::string& mapTn){
    std::string fnName = "__aiml_ser_"+sanitize(mapTn);
    if(auto* const f=ctx.module().getFunction(fnName); f != nullptr) { return f; }
    std::string keyTn = mapKeyTn(mapTn);
    std::string valTn = mapValTn(mapTn);
    const bool intKey = (keyTn != "string");
    llvm::Type* const mapTy = ctx.getLLVMType(mapTn);

    auto savedIP = ctx.builder.saveIP();
    auto* const ft = llvm::FunctionType::get(i8pT(ctx),{ptrT(ctx)},false);
    auto* fn = llvm::Function::Create(ft,llvm::Function::InternalLinkage,fnName,ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->setName("mp");
    auto* const entry = llvm::BasicBlock::Create(ctx.context,"entry",fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Value* const writer = ctx.builder.CreateCall(gJwNew(ctx),{},"w");
    static_cast<void>(ctx.builder.CreateCall(gJwSetTyp(ctx),{writer,ctx.builder.CreateGlobalString(mapTn,"tn")}));

    llvm::Value* const cg  = ctx.builder.CreateStructGEP(mapTy,fn->getArg(0),0,"sg");
    llvm::Value* const cap = ctx.builder.CreateLoad(i32T(ctx),cg,"size");
    llvm::Value* const kg  = ctx.builder.CreateStructGEP(mapTy,fn->getArg(0),3,"kg");
    llvm::Value* const kp  = ctx.builder.CreateLoad(ptrT(ctx),kg,"kp");
    llvm::Value* const vg  = ctx.builder.CreateStructGEP(mapTy,fn->getArg(0),4,"vg");
    llvm::Value* const vp  = ctx.builder.CreateLoad(ptrT(ctx),vg,"vp");
    llvm::Value* const ek  = ctx.builder.CreateGlobalString("entries","ek");
    static_cast<void>(ctx.builder.CreateCall(gJwObjBgn(ctx),{writer,ek}));

    llvm::BasicBlock* const ph = ctx.builder.GetInsertBlock();
    llvm::BasicBlock* const lc = llvm::BasicBlock::Create(ctx.context,"lc",fn);
    llvm::BasicBlock* const lb = llvm::BasicBlock::Create(ctx.context,"lb",fn);
    llvm::BasicBlock* const we = llvm::BasicBlock::Create(ctx.context,"we",fn);
    llvm::BasicBlock* const se = llvm::BasicBlock::Create(ctx.context,"se",fn);
    llvm::BasicBlock* const le = llvm::BasicBlock::Create(ctx.context,"le",fn);
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(lc);
    llvm::PHINode* idx = ctx.builder.CreatePHI(i32T(ctx),2,"i");
    idx->addIncoming(ctx.builder.getInt32(0),ph);
    static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(idx,cap),lb,le));
    ctx.builder.SetInsertPoint(lb);
    static_cast<void>(ctx.builder.CreateBr(we));     // every slot < size is occupied
    ctx.builder.SetInsertPoint(we);
    llvm::Value* ks = nullptr;
    if(intKey){
        llvm::Value* const kep = ctx.builder.CreateGEP(i32T(ctx),kp,idx,"kep");
        llvm::Value* const kv  = ctx.builder.CreateLoad(i32T(ctx),kep,"kv");
        ks = StringUtils::intToString(ctx, kv);
    } else {
        llvm::Value* const kep = ctx.builder.CreateGEP(i8pT(ctx),kp,idx,"kep");
        ks = ctx.builder.CreateLoad(i8pT(ctx),kep,"ks");
    }
    if(valTn=="string"){
        llvm::Value* const vep=ctx.builder.CreateGEP(i8pT(ctx),vp,idx,"vep");
        static_cast<void>(ctx.builder.CreateCall(gJwMapStr(ctx),{writer,ks,ctx.builder.CreateLoad(i8pT(ctx),vep,"vs")}));
    } else if(valTn=="i64"||valTn=="u64"){
        llvm::Value* const vep=ctx.builder.CreateGEP(i64T(ctx),vp,idx,"vep");
        static_cast<void>(ctx.builder.CreateCall(gJwMapI64(ctx),{writer,ks,ctx.builder.CreateLoad(i64T(ctx),vep,"vv")}));
    } else if(valTn=="f32"){
        llvm::Value* const vep=ctx.builder.CreateGEP(f32T(ctx),vp,idx,"vep");
        static_cast<void>(ctx.builder.CreateCall(gJwMapF32(ctx),{writer,ks,ctx.builder.CreateLoad(f32T(ctx),vep,"vv")}));
    } else if(valTn=="f64"){
        llvm::Value* const vep=ctx.builder.CreateGEP(f64T(ctx),vp,idx,"vep");
        static_cast<void>(ctx.builder.CreateCall(gJwMapF64(ctx),{writer,ks,ctx.builder.CreateLoad(f64T(ctx),vep,"vv")}));
    } else {
        llvm::Value* const vep=ctx.builder.CreateGEP(i32T(ctx),vp,idx,"vep");
        static_cast<void>(ctx.builder.CreateCall(gJwMapI32(ctx),{writer,ks,ctx.builder.CreateLoad(i32T(ctx),vep,"vv")}));
    }
    static_cast<void>(ctx.builder.CreateBr(se));
    ctx.builder.SetInsertPoint(se);
    llvm::Value* const ni=ctx.builder.CreateAdd(idx,ctx.builder.getInt32(1),"ni");
    idx->addIncoming(ni,se);
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(le);
    static_cast<void>(ctx.builder.CreateCall(gJwObjEnd(ctx),{writer}));
    llvm::Value* const result=ctx.builder.CreateCall(gJwDone(ctx),{writer},"json");
    static_cast<void>(ctx.builder.CreateRet(result));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ─── helper: read scalar from reader into ptr ───────────────────────────────
// The declared default of a scalar field as a constant, if it is a literal
// (`[jobs, i32, 4]`, `[name, string, "app"]`, `[on, bool, true]`).  Anything
// else (an enum member, an expression) → nullptr: the field reads as zero /
// "" when the document lacks it, as before (spec/29 F29-16).
static const AIML::AST::LiteralExpr* literalDefault(const CompilerContext::StructMember& fm){
    if(!fm.initValue) { return nullptr; }
    auto* const lit = dynamic_cast<const AIML::AST::LiteralExpr*>(fm.initValue.get());
    if(lit == nullptr || lit->type=="null") { return nullptr; }
    return lit;
}

static bool parseLiteralNumber(const std::string& text, float64_t& out){
    if(text.empty()) { return false; }
    char* end=nullptr;
    if(text.size()>2 && text[0]=='0' && (text[1]=='x'||text[1]=='X')){
        out = static_cast<double>(aiml::rt::text_to_ulong_long(text.c_str(), &end, 16));
        return end != nullptr && *end==0;
    }
    out = aiml::rt::text_to_double(text.c_str(), &end);
    return end != nullptr && *end==0;
}

static void emitReadScalar(CompilerContext& ctx, llvm::Value* reader, llvm::Value* fkey,
                           llvm::Value* dst, const std::string& tn, llvm::Type* fmType,
                           const AIML::AST::LiteralExpr* dflt){
    float64_t num = 0.0;
    bool haveNum = false;
    if(dflt != nullptr && dflt->type!="string"){
        if(dflt->value=="true"){ num=1.0; haveNum=true; }
        else if(dflt->value=="false"){ num=0.0; haveNum=true; }
        else { haveNum = parseLiteralNumber(dflt->value, num); }
    }
    const std::string strDef = (dflt != nullptr && dflt->type=="string") ? dflt->value : std::string();
    llvm::Value* v = nullptr;
    if(tn=="string"){
        llvm::Value* const def = ctx.builder.CreateGlobalString(strDef, "sdef");
        v=ctx.builder.CreateCall(gJrStrd(ctx),{reader,fkey,def},"sv");
    }
    else if(tn=="path"){    // spec/42: read the text, store the interned path, drop the reader's dup
        llvm::Value* const def = ctx.builder.CreateGlobalString(strDef, "pdef");
        llvm::Value* const text=ctx.builder.CreateCall(gJrStrd(ctx),{reader,fkey,def},"ptext");
        v=ctx.builder.CreateCall(ctx.getFunction("aiml_path_intern",i8pT(ctx),{i8pT(ctx)}),{text},"pv");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_str_decref",ctx.builder.getVoidTy(),{i8pT(ctx)}),{text}));
    }
    else if(tn=="i64"||tn=="u64") {
        v=ctx.builder.CreateCall(gJrI64d(ctx),{reader,fkey,ctx.builder.getInt64(haveNum?static_cast<int64_t>(num):0)},"sv");
    }
    else if(tn=="f32") {
        v=ctx.builder.CreateCall(gJrF32d(ctx),{reader,fkey,llvm::ConstantFP::get(f32T(ctx),haveNum?num:0.0)},"sv");
    }
    else if(tn=="f64") {
        v=ctx.builder.CreateCall(gJrF64d(ctx),{reader,fkey,llvm::ConstantFP::get(f64T(ctx),haveNum?num:0.0)},"sv");
    }
    else if(tn=="bool"){
        llvm::Value* const bv=ctx.builder.CreateCall(gJrBoold(ctx),{reader,fkey,ctx.builder.getInt32((haveNum && num!=0.0)?1:0)},"bv");
        v=ctx.builder.CreateTrunc(bv,i8T(ctx));
    } else {
        v=ctx.builder.CreateCall(gJrI32d(ctx),{reader,fkey,ctx.builder.getInt32(haveNum?static_cast<int32_t>(static_cast<int64_t>(num)):0)},"sv");
        if(fmType != nullptr && !fmType->isIntegerTy(32)) {
            v=ctx.builder.CreateIntCast(v,fmType,true,"sc");
        }
    }
    static_cast<void>(ctx.builder.CreateStore(v,dst));
}

// ─── helper: read array element of primitive type via val_* (keyless) ────────
static llvm::Value* emitReadValElem(CompilerContext& ctx, llvm::Value* reader,
                                    llvm::Value* idx, const std::string& elemTn){
    if(elemTn=="string")        { return ctx.builder.CreateCall(gJrValStr(ctx),{reader,idx},"ve"); }
    if(elemTn=="i64"||elemTn=="u64") { return ctx.builder.CreateCall(gJrValI64(ctx),{reader,idx},"ve"); }
    if(elemTn=="f32")           { return ctx.builder.CreateCall(gJrValF32(ctx),{reader,idx},"ve"); }
    if(elemTn=="f64")           { return ctx.builder.CreateCall(gJrValF64(ctx),{reader,idx},"ve"); }
    if(elemTn=="bool"){
        llvm::Value* const bv=ctx.builder.CreateCall(gJrValBool(ctx),{reader,idx},"bv");
        return ctx.builder.CreateTrunc(bv,i8T(ctx));
    }
    return ctx.builder.CreateCall(gJrValI32(ctx),{reader,idx},"ve");
}

// ─── helper: read array element of primitive type via arr_* (keyed) ──────────
static llvm::Value* emitReadArrElem(CompilerContext& ctx, llvm::Value* reader,
                                    llvm::Value* key, llvm::Value* idx,
                                    const std::string& elemTn){
    if(elemTn=="string")        { return ctx.builder.CreateCall(gJrArrStr(ctx),{reader,key,idx},"ae"); }
    if(elemTn=="i64"||elemTn=="u64") { return ctx.builder.CreateCall(gJrArrI64(ctx),{reader,key,idx},"ae"); }
    if(elemTn=="f32")           { return ctx.builder.CreateCall(gJrArrF32(ctx),{reader,key,idx},"ae"); }
    if(elemTn=="f64")           { return ctx.builder.CreateCall(gJrArrF64(ctx),{reader,key,idx},"ae"); }
    if(elemTn=="bool"){
        llvm::Value* const bv=ctx.builder.CreateCall(gJrArrBool(ctx),{reader,key,idx},"bv");
        return ctx.builder.CreateTrunc(bv,i8T(ctx));
    }
    return ctx.builder.CreateCall(gJrArrI32(ctx),{reader,key,idx},"ae");
}

// ─── emitReadValListElements ─────────────────────────────────────────────────
// Reads elements from subReader (positioned at a JSON array, val_* API)
// into listAlloca (list<elemTn>). Recursive: handles list<Struct>,
// list<list<T>>, and scalar elements at any nesting depth.
static void emitReadValListElements(CompilerContext& ctx, llvm::Value* subReader,
                                     llvm::Value* listAlloca, const std::string& elemTn,
                                     llvm::Function* parentFn, const std::string& lbl)
{
    llvm::Value* const cnt = ctx.builder.CreateCall(gJrValLen(ctx), {subReader}, "cnt");
    auto* const ph = ctx.builder.GetInsertBlock();
    auto* const lc = llvm::BasicBlock::Create(ctx.context, lbl+"_lc", parentFn);
    auto* const lb = llvm::BasicBlock::Create(ctx.context, lbl+"_lb", parentFn);
    auto* const le = llvm::BasicBlock::Create(ctx.context, lbl+"_le", parentFn);
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(lc);
    llvm::PHINode* idx = ctx.builder.CreatePHI(i32T(ctx), 2, lbl+"_i");
    idx->addIncoming(ctx.builder.getInt32(0), ph);
    static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(idx, cnt), lb, le));
    ctx.builder.SetInsertPoint(lb);

    if(ctx.classes.count(elemTn) != 0 && ctx.classes[elemTn].type != nullptr){
        llvm::StructType* const subSt = ctx.classes[elemTn].type;
        const uint64_t subSz = ctx.module().getDataLayout().getTypeAllocSize(subSt);
        llvm::Value* const sr = ctx.builder.CreateCall(gJrValSub(ctx), {subReader, idx}, "sr");
        auto* const srOk   = llvm::BasicBlock::Create(ctx.context, lbl+"_srok",   parentFn);
        auto* const srDone = llvm::BasicBlock::Create(ctx.context, lbl+"_srdone", parentFn);
        static_cast<void>(ctx.builder.CreateCondBr(
            ctx.builder.CreateICmpNE(sr, llvm::Constant::getNullValue(ptrT(ctx))),
            srOk, srDone));
        ctx.builder.SetInsertPoint(srOk);
        llvm::Value* const tmp = ctx.createEntryAlloca(subSt, "stmp");
        static_cast<void>(ctx.builder.CreateMemSet(tmp, ctx.builder.getInt8(0), subSz, llvm::MaybeAlign(8)));
        emitDeserStructFields(ctx, sr, tmp, elemTn, parentFn);
        llvm::Value* const sval = ctx.builder.CreateLoad(subSt, tmp, "sval");
        ListImpl::push(ctx, listAlloca, sval);
        static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx), {sr}));
        static_cast<void>(ctx.builder.CreateBr(srDone));
        ctx.builder.SetInsertPoint(srDone);
    } else if(isRefType(elemTn) || isPtrType(elemTn)){
        // list<ref<T>> / list<ptr<T>>: deserialize each JSON object into a
        // fresh heap struct, then push the pointer into the list.
        std::string innerTn = isRefType(elemTn) ? refInner(elemTn) : ptrInner(elemTn);
        if(ctx.classes.count(innerTn) != 0 && ctx.classes[innerTn].type != nullptr){
            llvm::StructType* const subSt = ctx.classes[innerTn].type;
            const uint64_t subSz = ctx.module().getDataLayout().getTypeAllocSize(subSt);
            llvm::Value* const sr = ctx.builder.CreateCall(gJrValSub(ctx), {subReader, idx}, "sr");
            auto* const srOk   = llvm::BasicBlock::Create(ctx.context, lbl+"_rsrok",   parentFn);
            auto* const srNull = llvm::BasicBlock::Create(ctx.context, lbl+"_rsrnull", parentFn);
            auto* const srDone = llvm::BasicBlock::Create(ctx.context, lbl+"_rsrdone", parentFn);
            static_cast<void>(ctx.builder.CreateCondBr(
                ctx.builder.CreateICmpNE(sr, llvm::Constant::getNullValue(ptrT(ctx))),
                srOk, srNull));
            // calloc(1, subSz) — heap-allocate inner struct, zero-init
            ctx.builder.SetInsertPoint(srOk);
            llvm::Function* callocFn = ctx.module().getFunction("calloc");
            if(callocFn == nullptr){
                llvm::FunctionType* const ct = llvm::FunctionType::get(
                    ptrT(ctx), {szT(ctx), szT(ctx)}, false);
                callocFn = llvm::Function::Create(ct, llvm::Function::ExternalLinkage,
                    "calloc", ctx.module());
            }
            llvm::Value* const heap = ctx.builder.CreateCall(callocFn,
                {ctx.getSizeConst(1), ctx.getSizeConst(subSz)}, "rheap");
            emitDeserStructFields(ctx, sr, heap, innerTn, parentFn);
            ListImpl::push(ctx, listAlloca, heap);
            static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx), {sr}));
            static_cast<void>(ctx.builder.CreateBr(srDone));
            // Null sub-reader → push null pointer.
            ctx.builder.SetInsertPoint(srNull);
            ListImpl::push(ctx, listAlloca,
                llvm::Constant::getNullValue(ptrT(ctx)));
            static_cast<void>(ctx.builder.CreateBr(srDone));
            ctx.builder.SetInsertPoint(srDone);
        }
    } else if(isListType(elemTn)){
        std::string innerElemTn = listElem(elemTn);
        llvm::Value* const isr = ctx.builder.CreateCall(gJrValSub(ctx), {subReader, idx}, "isr");
        if(ctx.memV3 && ctx.isMemV3ContainerHandle(elemTn)){
            // spec/61 §5.7: nested inner list element = HANDLE. Heap-allocate, fill, push pointer.
            llvm::Type* const innerElemTy = listElemStrideTy(ctx, innerElemTn);
            llvm::Function* const nwh = ctx.getFunction("aiml_list_handle_new", ptrT(ctx), {});
            llvm::Value* const ih = ctx.builder.CreateCall(nwh,{},"deser_vilh");
            ListImpl::initList(ctx, ih, innerElemTy, 4);
            auto* const isrOk   = llvm::BasicBlock::Create(ctx.context, lbl+"_visrok",   parentFn);
            auto* const isrDone = llvm::BasicBlock::Create(ctx.context, lbl+"_visrdone", parentFn);
            static_cast<void>(ctx.builder.CreateCondBr(
                ctx.builder.CreateICmpNE(isr, llvm::Constant::getNullValue(ptrT(ctx))), isrOk, isrDone));
            ctx.builder.SetInsertPoint(isrOk);
            emitReadValListElements(ctx, isr, ih, innerElemTn, parentFn, lbl+"i");
            static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx), {isr}));
            static_cast<void>(ctx.builder.CreateBr(isrDone));
            ctx.builder.SetInsertPoint(isrDone);
            ListImpl::push(ctx, listAlloca, ih);
        } else {
            llvm::Type* const innerListTy = ctx.getLLVMType(elemTn);
            llvm::Type* const innerElemTy = ctx.getLLVMType(innerElemTn);
            llvm::Value* const ilAlloca = ctx.createEntryAlloca(innerListTy, "ila");
            ListImpl::initList(ctx, ilAlloca, innerElemTy, 4);
            auto* const isrOk   = llvm::BasicBlock::Create(ctx.context, lbl+"_isrok",   parentFn);
            auto* const isrDone = llvm::BasicBlock::Create(ctx.context, lbl+"_isrdone", parentFn);
            static_cast<void>(ctx.builder.CreateCondBr(
                ctx.builder.CreateICmpNE(isr, llvm::Constant::getNullValue(ptrT(ctx))),
                isrOk, isrDone));
            ctx.builder.SetInsertPoint(isrOk);
            emitReadValListElements(ctx, isr, ilAlloca, innerElemTn, parentFn, lbl+"i");
            static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx), {isr}));
            static_cast<void>(ctx.builder.CreateBr(isrDone));
            ctx.builder.SetInsertPoint(isrDone);
            llvm::Value* const ilVal = ctx.builder.CreateLoad(innerListTy, ilAlloca, "ilval");
            ListImpl::push(ctx, listAlloca, ilVal);
        }
    } else {
        llvm::Value* const ie = emitReadValElem(ctx, subReader, idx, elemTn);
        ListImpl::push(ctx, listAlloca, ie);
    }
    llvm::Value* const ni = ctx.builder.CreateAdd(idx, ctx.builder.getInt32(1), "ni");
    idx->addIncoming(ni, ctx.builder.GetInsertBlock());
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(le);
}

// ─── helper: deserialize struct fields from a reader into structPtr ──────────
// reader must be a valid (non-null) reader pointing at a JSON object.
// Handles scalar fields, list fields (including list<list<T>>), and map fields.
static void emitDeserStructFields(CompilerContext& ctx, llvm::Value* reader,
                                  llvm::Value* structPtr, const std::string& typeName,
                                  llvm::Function* parentFn){
    if(ctx.classes.count(typeName) == 0) { return; }
    llvm::StructType* const st = ctx.classes[typeName].type;
    if(st == nullptr) { return; }
    for(auto& [fname,fm]: sortedMembers(ctx,typeName)){
        const std::string& fkeyName = fm.alias.empty() ? fname : fm.alias;   // spec/15
        llvm::Value* const fkey = ctx.builder.CreateGlobalString(fkeyName,"fk_"+fname);
        llvm::Value* const fieldPtr = ctx.builder.CreateStructGEP(st,structPtr,fm.index,"fp_"+fname);
        std::string tn = fm.typeName;

        if(isListType(tn)){
            std::string elemTn = listElem(tn);
            // §5.7: nested container element = HANDLE (ptr stride) so deser/encode/free agree.
            llvm::Type* const elemTy = listElemStrideTy(ctx, elemTn);
            // spec/61 §5 (memV3): a list FIELD is a refcounted HANDLE pointer, not an inline struct.
            // Allocate the handle, store it into the field, and target it for initList/push — else the
            // {size,cap,data} is written into the 8-byte ptr field and a later `.len`/`.at` derefs
            // garbage (deserialize of any model with a list field crashed — test_serialize_struct and
            // the whole JSON serialize/persist cluster).
            llvm::Value* listTgt = fieldPtr;
            if(ctx.memV3 && ctx.isMemV3ContainerHandle(tn)){
                llvm::Function* const nw = ctx.getFunction("aiml_list_handle_new", ptrT(ctx), {});
                listTgt = ctx.builder.CreateCall(nw,{},"deser_lh");
                static_cast<void>(ctx.builder.CreateStore(listTgt,fieldPtr));
            }
            ListImpl::initList(ctx,listTgt,elemTy,4);
            llvm::Value* const cnt = ctx.builder.CreateCall(gJrArrLen(ctx),{reader,fkey},"cnt");
            llvm::BasicBlock* const ph = ctx.builder.GetInsertBlock();
            llvm::BasicBlock* const lc = llvm::BasicBlock::Create(ctx.context,fname+"_dlc",parentFn);
            llvm::BasicBlock* const lb = llvm::BasicBlock::Create(ctx.context,fname+"_dlb",parentFn);
            llvm::BasicBlock* const le = llvm::BasicBlock::Create(ctx.context,fname+"_dle",parentFn);
            static_cast<void>(ctx.builder.CreateBr(lc));
            ctx.builder.SetInsertPoint(lc);
            llvm::PHINode* idx = ctx.builder.CreatePHI(i32T(ctx),2,"dli");
            idx->addIncoming(ctx.builder.getInt32(0),ph);
            static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(idx,cnt),lb,le));
            ctx.builder.SetInsertPoint(lb);

            if(ctx.isRefcountModel(elemTn) && ctx.classes.count(elemTn) != 0 && ctx.classes[elemTn].type != nullptr){
                // AIML v2: list<Model> element is a %M* → alloc a refcounted MODL shell (rc=1,
                // zeroed = decode precondition), decode the sub-object into it, push the POINTER
                // (the list owns that reference). Null sub-reader → push null (index alignment).
                auto& ci2 = ctx.classes[elemTn];
                const uint64_t subSz = (ci2.padded_size > 0)
                    ? static_cast<uint64_t>(ci2.padded_size)
                    : ctx.module().getDataLayout().getTypeAllocSize(ci2.type);
                llvm::Value* const sr = ctx.builder.CreateCall(gJrArrSub(ctx),{reader,fkey,idx},"msr");
                llvm::BasicBlock* const srOk   = llvm::BasicBlock::Create(ctx.context,fname+"_msrok",parentFn);
                llvm::BasicBlock* const srNull = llvm::BasicBlock::Create(ctx.context,fname+"_msrnull",parentFn);
                llvm::BasicBlock* const srDone = llvm::BasicBlock::Create(ctx.context,fname+"_msrdone",parentFn);
                static_cast<void>(ctx.builder.CreateCondBr(
                    ctx.builder.CreateICmpNE(sr,llvm::Constant::getNullValue(ptrT(ctx))),srOk,srNull));
                ctx.builder.SetInsertPoint(srOk);
                llvm::Function* const allocFn = ctx.getFunction("aiml_model_alloc", ptrT(ctx), { ctx.getSizeType() });
                llvm::Value* const obj = ctx.builder.CreateCall(allocFn, { ctx.getSizeConst(subSz) }, "msr_alloc");
                emitDeserStructFields(ctx,sr,obj,elemTn,parentFn);
                ListImpl::push(ctx,listTgt,obj);
                static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{sr}));
                static_cast<void>(ctx.builder.CreateBr(srDone));
                ctx.builder.SetInsertPoint(srNull);
                ListImpl::push(ctx,listTgt,llvm::Constant::getNullValue(ptrT(ctx)));
                static_cast<void>(ctx.builder.CreateBr(srDone));
                ctx.builder.SetInsertPoint(srDone);
            } else if(ctx.classes.count(elemTn) != 0 && ctx.classes[elemTn].type != nullptr){
                // list<Struct>: sub-reader per element
                llvm::StructType* const subSt = ctx.classes[elemTn].type;
                const uint64_t subSz = ctx.module().getDataLayout().getTypeAllocSize(subSt);
                llvm::Value* const sr = ctx.builder.CreateCall(gJrArrSub(ctx),{reader,fkey,idx},"sr");
                // null-safe: skip if sub-reader is null
                llvm::BasicBlock* const srOk = llvm::BasicBlock::Create(ctx.context,fname+"_srok",parentFn);
                llvm::BasicBlock* const srDone = llvm::BasicBlock::Create(ctx.context,fname+"_srdone",parentFn);
                static_cast<void>(ctx.builder.CreateCondBr(
                    ctx.builder.CreateICmpNE(sr,llvm::Constant::getNullValue(ptrT(ctx))),srOk,srDone));
                ctx.builder.SetInsertPoint(srOk);
                llvm::Value* const tmp = ctx.createEntryAlloca(subSt,"stmp");
                // zero-init: string fields → null (but gJrStr returns strdup("") so safe)
                // Still zero-init lists/maps need explicit initList/initMap below
                static_cast<void>(ctx.builder.CreateMemSet(tmp,ctx.builder.getInt8(0),subSz,llvm::MaybeAlign(8)));
                // recursively deserialize sub-struct fields
                emitDeserStructFields(ctx,sr,tmp,elemTn,parentFn);
                // load struct value from alloca so push copies struct data (not pointer)
                llvm::Value* const sval = ctx.builder.CreateLoad(subSt,tmp,"sval");
                ListImpl::push(ctx,listTgt,sval);
                static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{sr}));
                static_cast<void>(ctx.builder.CreateBr(srDone));
                ctx.builder.SetInsertPoint(srDone);
            } else if(isRefType(elemTn) || isPtrType(elemTn)){
                // list<ref<T>> / list<ptr<T>>: per element, calloc a heap T,
                // deserialize into it, push the pointer into the list.  Null
                // sub-reader → push null pointer (preserves index alignment).
                std::string innerTn = isRefType(elemTn) ? refInner(elemTn) : ptrInner(elemTn);
                if(ctx.classes.count(innerTn) != 0 && ctx.classes[innerTn].type != nullptr){
                    llvm::StructType* const subSt = ctx.classes[innerTn].type;
                    const uint64_t subSz = ctx.module().getDataLayout().getTypeAllocSize(subSt);
                    llvm::Value* const sr = ctx.builder.CreateCall(gJrArrSub(ctx),{reader,fkey,idx},"rsr");
                    llvm::BasicBlock* const srOk   = llvm::BasicBlock::Create(ctx.context,fname+"_rsrok",parentFn);
                    llvm::BasicBlock* const srNull = llvm::BasicBlock::Create(ctx.context,fname+"_rsrnull",parentFn);
                    llvm::BasicBlock* const srDone = llvm::BasicBlock::Create(ctx.context,fname+"_rsrdone",parentFn);
                    static_cast<void>(ctx.builder.CreateCondBr(
                        ctx.builder.CreateICmpNE(sr,llvm::Constant::getNullValue(ptrT(ctx))),srOk,srNull));
                    ctx.builder.SetInsertPoint(srOk);
                    llvm::Function* callocFn = ctx.module().getFunction("calloc");
                    if(callocFn == nullptr){
                        llvm::FunctionType* const ct = llvm::FunctionType::get(
                            ptrT(ctx), {szT(ctx), szT(ctx)}, false);
                        callocFn = llvm::Function::Create(ct, llvm::Function::ExternalLinkage,
                            "calloc", ctx.module());
                    }
                    llvm::Value* const heap = ctx.builder.CreateCall(callocFn,
                        {ctx.getSizeConst(1), ctx.getSizeConst(subSz)}, "rheap");
                    emitDeserStructFields(ctx,sr,heap,innerTn,parentFn);
                    ListImpl::push(ctx,listTgt,heap);
                    static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{sr}));
                    static_cast<void>(ctx.builder.CreateBr(srDone));
                    ctx.builder.SetInsertPoint(srNull);
                    ListImpl::push(ctx,listTgt,llvm::Constant::getNullValue(ptrT(ctx)));
                    static_cast<void>(ctx.builder.CreateBr(srDone));
                    ctx.builder.SetInsertPoint(srDone);
                }
            } else if(isListType(elemTn)){
                // list<list<T>> (any depth/struct): sub-reader per inner array, recurse.
                std::string innerElemTn = listElem(elemTn);
                llvm::Value* const isr = ctx.builder.CreateCall(gJrArrSub(ctx),{reader,fkey,idx},"isr");
                if(ctx.memV3 && ctx.isMemV3ContainerHandle(elemTn)){
                    // spec/61 §5.7: nested inner list element = refcounted HANDLE. Allocate a heap
                    // handle, fill it, push the HANDLE POINTER (8B) — matches serFieldSubtree free
                    // (elem_size = ptr, inner LIST_PTR) and the .get/access handle load.
                    llvm::Type* const innerElemTy = listElemStrideTy(ctx, innerElemTn);
                    llvm::Function* const nwh = ctx.getFunction("aiml_list_handle_new", ptrT(ctx), {});
                    llvm::Value* const ih = ctx.builder.CreateCall(nwh,{},"deser_ilh");
                    ListImpl::initList(ctx,ih,innerElemTy,4);
                    llvm::BasicBlock* const isrOk = llvm::BasicBlock::Create(ctx.context,fname+"_isrok",parentFn);
                    llvm::BasicBlock* const isrDone = llvm::BasicBlock::Create(ctx.context,fname+"_isrdone",parentFn);
                    static_cast<void>(ctx.builder.CreateCondBr(
                        ctx.builder.CreateICmpNE(isr,llvm::Constant::getNullValue(ptrT(ctx))),isrOk,isrDone));
                    ctx.builder.SetInsertPoint(isrOk);
                    emitReadValListElements(ctx,isr,ih,innerElemTn,parentFn,fname+"_il");
                    static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{isr}));
                    static_cast<void>(ctx.builder.CreateBr(isrDone));
                    ctx.builder.SetInsertPoint(isrDone);
                    ListImpl::push(ctx,listTgt,ih);
                } else {
                    llvm::Type* const innerListTy = ctx.getLLVMType(elemTn);
                    llvm::Type* const innerElemTy = ctx.getLLVMType(innerElemTn);
                    llvm::Value* const ilAlloca = ctx.createEntryAlloca(innerListTy,"ila");
                    ListImpl::initList(ctx,ilAlloca,innerElemTy,4);
                    llvm::BasicBlock* const isrOk = llvm::BasicBlock::Create(ctx.context,fname+"_isrok",parentFn);
                    llvm::BasicBlock* const isrDone = llvm::BasicBlock::Create(ctx.context,fname+"_isrdone",parentFn);
                    static_cast<void>(ctx.builder.CreateCondBr(
                        ctx.builder.CreateICmpNE(isr,llvm::Constant::getNullValue(ptrT(ctx))),isrOk,isrDone));
                    ctx.builder.SetInsertPoint(isrOk);
                    emitReadValListElements(ctx,isr,ilAlloca,innerElemTn,parentFn,fname+"_il");
                    static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{isr}));
                    static_cast<void>(ctx.builder.CreateBr(isrDone));
                    ctx.builder.SetInsertPoint(isrDone);
                    llvm::Value* const ilVal = ctx.builder.CreateLoad(innerListTy,ilAlloca,"ilval");
                    ListImpl::push(ctx,listTgt,ilVal);
                }
            } else {
                // list of primitives
                llvm::Value* const elem = emitReadArrElem(ctx,reader,fkey,idx,elemTn);
                ListImpl::push(ctx,listTgt,elem);
            }
            llvm::Value* const ni=ctx.builder.CreateAdd(idx,ctx.builder.getInt32(1),"ni");
            idx->addIncoming(ni,ctx.builder.GetInsertBlock());
            static_cast<void>(ctx.builder.CreateBr(lc));
            ctx.builder.SetInsertPoint(le);
        } else if(isMapType(tn)){
            std::string keyTn = mapKeyTn(tn);
            std::string valTn = mapValTn(tn);
            const bool intKey = (keyTn != "string");
            llvm::Type* const keyTy = intKey ? i32T(ctx) : ctx.getLLVMType("string");
            llvm::Type* const valTy = ctx.getLLVMType(valTn);
            llvm::StructType* const mapTy = MapImpl::getMapStructType(ctx,keyTy,valTy);
            // spec/61 §5 (memV3): a map FIELD is a refcounted HANDLE pointer (see the list case above).
            llvm::Value* mapTgt = fieldPtr;
            if(ctx.memV3 && ctx.isMemV3ContainerHandle(tn)){
                llvm::Function* const nw = ctx.getFunction("aiml_map_handle_new", ptrT(ctx), {});
                mapTgt = ctx.builder.CreateCall(nw,{},"deser_mh");
                static_cast<void>(ctx.builder.CreateStore(mapTgt,fieldPtr));
            }
            MapImpl::initMap(ctx,mapTgt,keyTy,valTy,8);
            llvm::Value* const cnt = ctx.builder.CreateCall(gJrMapCount(ctx),{reader,fkey},"cnt");
            llvm::BasicBlock* const ph = ctx.builder.GetInsertBlock();
            llvm::BasicBlock* const lc = llvm::BasicBlock::Create(ctx.context,fname+"_dmc",parentFn);
            llvm::BasicBlock* const lb = llvm::BasicBlock::Create(ctx.context,fname+"_dmb",parentFn);
            llvm::BasicBlock* const le = llvm::BasicBlock::Create(ctx.context,fname+"_dme",parentFn);
            static_cast<void>(ctx.builder.CreateBr(lc));
            ctx.builder.SetInsertPoint(lc);
            llvm::PHINode* idx = ctx.builder.CreatePHI(i32T(ctx),2,"dmi");
            idx->addIncoming(ctx.builder.getInt32(0),ph);
            static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(idx,cnt),lb,le));
            ctx.builder.SetInsertPoint(lb);
            llvm::Value* kv = nullptr;
            // aiml_jr_map_key / _val_str return OWNED heap dups (yyjson_wrapper). MapImpl::put now
            // DUPS string keys/values into map-owned storage (§8), so free the reader's dup after
            // put — otherwise it leaks (was leaking regardless, pre-§8).
            llvm::Function* const decf = ctx.getFunction("aiml_str_decref",ctx.builder.getVoidTy(),{i8pT(ctx)});
            llvm::Value* keyDup = nullptr;
            if(intKey){
                // enum/integer key: JSON key is a string like "1" → convert via atoi, then free it.
                keyDup = ctx.builder.CreateCall(gJrMapKey(ctx),{reader,fkey,idx},"ks");
                llvm::Function* const atoiFn = ctx.getFunction("atoi",i32T(ctx),{i8pT(ctx)});
                kv = ctx.builder.CreateCall(atoiFn,{keyDup},"k");
            } else {
                kv = ctx.builder.CreateCall(gJrMapKey(ctx),{reader,fkey,idx},"k");
            }
            llvm::Value* vv = nullptr;
            if(valTn=="string")        { vv=ctx.builder.CreateCall(gJrMapValStr(ctx),{reader,fkey,idx},"v"); }
            else if(valTn=="i64"||valTn=="u64") { vv=ctx.builder.CreateCall(gJrMapValI64(ctx),{reader,fkey,idx},"v"); }
            else if(valTn=="f32")      { vv=ctx.builder.CreateCall(gJrMapValF32(ctx),{reader,fkey,idx},"v"); }
            else if(valTn=="f64")      { vv=ctx.builder.CreateCall(gJrMapValF64(ctx),{reader,fkey,idx},"v"); }
            else                       { vv=ctx.builder.CreateCall(gJrMapValI32(ctx),{reader,fkey,idx},"v"); }
            MapImpl::put(ctx,mapTgt,kv,vv,mapTy,valTn=="string");
            if(intKey && keyDup != nullptr) { static_cast<void>(ctx.builder.CreateCall(decf,{keyDup})); }   // reader dup of the int-key string
            else if(!intKey)     { static_cast<void>(ctx.builder.CreateCall(decf,{kv})); } else {
                // No other case.
            }       // reader dup of the string key
            if(valTn=="string")  { static_cast<void>(ctx.builder.CreateCall(decf,{vv})); }       // reader dup of the string value
            llvm::Value* const ni=ctx.builder.CreateAdd(idx,ctx.builder.getInt32(1),"ni");
            idx->addIncoming(ni,ctx.builder.GetInsertBlock());
            static_cast<void>(ctx.builder.CreateBr(lc));
            ctx.builder.SetInsertPoint(le);
        } else if(const std::string un = unionInnerOf(ctx, tn); !un.empty()){
            // union field (spec/78 §6): read the sub-object, map its "__type" to a
            // tag, deserialize the variant model, and store the box pointer.  A
            // missing sub-object (null sub-reader) leaves the field null (zero-init).
            llvm::Value* const sr = ctx.builder.CreateCall(gJrSub(ctx),{reader,fkey},"usr");
            llvm::BasicBlock* const okBB = llvm::BasicBlock::Create(ctx.context,fname+"_usrok",parentFn);
            llvm::BasicBlock* const doneBB = llvm::BasicBlock::Create(ctx.context,fname+"_usrdone",parentFn);
            static_cast<void>(ctx.builder.CreateCondBr(
                ctx.builder.CreateICmpNE(sr,llvm::Constant::getNullValue(ptrT(ctx))),okBB,doneBB));
            ctx.builder.SetInsertPoint(okBB);
            llvm::Value* const box = emitReadUnionFromReader(ctx,sr,un,parentFn);
            static_cast<void>(ctx.builder.CreateStore(box,fieldPtr));
            static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{sr}));
            static_cast<void>(ctx.builder.CreateBr(doneBB));
            ctx.builder.SetInsertPoint(doneBB);
        } else if(ctx.classes.count(tn) != 0 && ctx.classes[tn].type != nullptr){
            // nested struct.  A missing sub-object reads through a NULL reader:
            // every read is null-safe and yields the field's default, so the
            // struct gets its declared defaults, "" strings and empty
            // containers — before, it stayed zero (null strings and handles).
            llvm::Value* const sr = ctx.builder.CreateCall(gJrSub(ctx),{reader,fkey},"sr");
            emitDeserStructFields(ctx,sr,fieldPtr,tn,parentFn);
            static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{sr}));
        } else {
            // scalar, with its declared default for a missing key / null
            emitReadScalar(ctx,reader,fkey,fieldPtr,tn,fm.type,literalDefault(fm));
        }
    }
}

// ─── emitDeserializeStruct ────────────────────────────────────────────────────
// Emits IR function: __aiml_deser_TYPENAME(ptr json) -> ptr (heap struct, caller memcpy's)
static llvm::Function* emitDeserializeStruct(CompilerContext& ctx,
                                             const std::string& typeName){
    std::string fnName = "__aiml_deser_"+typeName;
    if(auto* const f=ctx.module().getFunction(fnName); f != nullptr) { return f; }
    if(ctx.classes.count(typeName) == 0) { return nullptr; }
    llvm::StructType* const st = ctx.classes[typeName].type;
    if(st == nullptr) { return nullptr; }

    auto savedIP = ctx.builder.saveIP();
    auto* const ft = llvm::FunctionType::get(ptrT(ctx),{i8pT(ctx)},false);
    auto* fn = llvm::Function::Create(ft,llvm::Function::InternalLinkage,fnName,ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->setName("json");
    auto* const entry = llvm::BasicBlock::Create(ctx.context,"entry",fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Value* const reader = ctx.builder.CreateCall(gJrParse(ctx),{fn->getArg(0)},"r");
    llvm::Function* const mallocFn = ctx.getFunction("malloc",ptrT(ctx),{szT(ctx)});
    const uint64_t sz = ctx.module().getDataLayout().getTypeAllocSize(st);
    llvm::Value* const heap = ctx.builder.CreateCall(mallocFn,{llvm::ConstantInt::get(szT(ctx), sz)},"hp");
    // zero-init entire struct — prevents null pointers for string/list/map fields
    static_cast<void>(ctx.builder.CreateMemSet(heap,ctx.builder.getInt8(0),sz,llvm::MaybeAlign(8)));

    emitDeserStructFields(ctx,reader,heap,typeName,fn);

    static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{reader}));
    static_cast<void>(ctx.builder.CreateRet(heap));
    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ─── emitDeserializeList ──────────────────────────────────────────────────────
static llvm::Function* emitDeserializeList(CompilerContext& ctx,
                                           const std::string& listTn){
    std::string fnName = "__aiml_deser_"+sanitize(listTn);
    if(auto* const f=ctx.module().getFunction(fnName); f != nullptr) { return f; }
    std::string elemTn = listElem(listTn);
    llvm::Type* const elemTy = listElemStrideTy(ctx, elemTn);  // §5.7 nested container element = ptr stride
    llvm::Type* const listTy = ctx.getLLVMType(listTn);

    auto savedIP = ctx.builder.saveIP();
    auto* const ft = llvm::FunctionType::get(ptrT(ctx),{i8pT(ctx)},false);
    auto* fn = llvm::Function::Create(ft,llvm::Function::InternalLinkage,fnName,ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->setName("json");
    auto* const entry = llvm::BasicBlock::Create(ctx.context,"entry",fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Value* const reader = ctx.builder.CreateCall(gJrParse(ctx),{fn->getArg(0)},"r");
    // spec/61 §5 (memV3): a list value is a refcounted HANDLE — the caller's
    // `decl` adopts and later releases it, so it must come from the handle
    // allocator (a bare malloc'd struct made that release read the missing
    // header in front of it).
    llvm::Value* heap = nullptr;
    if(ctx.memV3 && ctx.isMemV3ContainerHandle(listTn)){
        heap = ctx.builder.CreateCall(ctx.getFunction("aiml_list_handle_new",ptrT(ctx),{}),{},"hp");
    } else {
        llvm::Function* const mallocFn = ctx.getFunction("malloc",ptrT(ctx),{szT(ctx)});
        const uint64_t lsz = ctx.module().getDataLayout().getTypeAllocSize(listTy);
        heap = ctx.builder.CreateCall(mallocFn,{ctx.getSizeConst(lsz)},"hp");
    }
    ListImpl::initList(ctx,heap,elemTy,4);

    llvm::Value* const vk  = ctx.builder.CreateGlobalString("values","vk");
    llvm::Value* const cnt = ctx.builder.CreateCall(gJrArrLen(ctx),{reader,vk},"cnt");

    llvm::BasicBlock* const ph = ctx.builder.GetInsertBlock();
    llvm::BasicBlock* const lc = llvm::BasicBlock::Create(ctx.context,"lc",fn);
    llvm::BasicBlock* const lb = llvm::BasicBlock::Create(ctx.context,"lb",fn);
    llvm::BasicBlock* const le = llvm::BasicBlock::Create(ctx.context,"le",fn);
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(lc);
    llvm::PHINode* idx = ctx.builder.CreatePHI(i32T(ctx),2,"i");
    idx->addIncoming(ctx.builder.getInt32(0),ph);
    static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(idx,cnt),lb,le));
    ctx.builder.SetInsertPoint(lb);
    if(ctx.classes.count(elemTn) != 0 && ctx.classes[elemTn].type != nullptr){
        // list<Struct>: sub-reader, deserialize into temp alloca, push
        llvm::StructType* const subSt = ctx.classes[elemTn].type;
        const uint64_t subSz = ctx.module().getDataLayout().getTypeAllocSize(subSt);
        llvm::Value* const sr = ctx.builder.CreateCall(gJrArrSub(ctx),{reader,vk,idx},"sr");
        llvm::BasicBlock* const srOk = llvm::BasicBlock::Create(ctx.context,"dl_srok",fn);
        llvm::BasicBlock* const srDone = llvm::BasicBlock::Create(ctx.context,"dl_srdone",fn);
        static_cast<void>(ctx.builder.CreateCondBr(
            ctx.builder.CreateICmpNE(sr,llvm::Constant::getNullValue(ptrT(ctx))),srOk,srDone));
        ctx.builder.SetInsertPoint(srOk);
        llvm::Value* const tmp = ctx.createEntryAlloca(subSt,"stmp");
        static_cast<void>(ctx.builder.CreateMemSet(tmp,ctx.builder.getInt8(0),subSz,llvm::MaybeAlign(8)));
        emitDeserStructFields(ctx,sr,tmp,elemTn,fn);
        llvm::Value* const sval = ctx.builder.CreateLoad(subSt,tmp,"sval");
        ListImpl::push(ctx,heap,sval);
        static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{sr}));
        static_cast<void>(ctx.builder.CreateBr(srDone));
        ctx.builder.SetInsertPoint(srDone);
    } else if(isListType(elemTn)){
        // list<list<T>> (any depth/struct): sub-reader for inner array, recurse
        std::string innerElemTn = listElem(elemTn);
        llvm::Value* const isr = ctx.builder.CreateCall(gJrArrSub(ctx),{reader,vk,idx},"isr");
        if(ctx.memV3 && ctx.isMemV3ContainerHandle(elemTn)){
            // spec/61 §5.7: nested inner list element = HANDLE. Heap-allocate, fill, push pointer.
            llvm::Type* const innerElemTy = listElemStrideTy(ctx, innerElemTn);
            llvm::Function* const nwh = ctx.getFunction("aiml_list_handle_new", ptrT(ctx), {});
            llvm::Value* const ih = ctx.builder.CreateCall(nwh,{},"deser_dlh");
            ListImpl::initList(ctx,ih,innerElemTy,4);
            llvm::BasicBlock* const isrOk = llvm::BasicBlock::Create(ctx.context,"dl_isrok",fn);
            llvm::BasicBlock* const isrDone = llvm::BasicBlock::Create(ctx.context,"dl_isrdone",fn);
            static_cast<void>(ctx.builder.CreateCondBr(
                ctx.builder.CreateICmpNE(isr,llvm::Constant::getNullValue(ptrT(ctx))),isrOk,isrDone));
            ctx.builder.SetInsertPoint(isrOk);
            emitReadValListElements(ctx,isr,ih,innerElemTn,fn,"dl_il");
            static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{isr}));
            static_cast<void>(ctx.builder.CreateBr(isrDone));
            ctx.builder.SetInsertPoint(isrDone);
            ListImpl::push(ctx,heap,ih);
        } else {
            llvm::Type* const innerListTy = ctx.getLLVMType(elemTn);
            llvm::Type* const innerElemTy = ctx.getLLVMType(innerElemTn);
            llvm::Value* const ilAlloca = ctx.createEntryAlloca(innerListTy,"ila");
            ListImpl::initList(ctx,ilAlloca,innerElemTy,4);
            llvm::BasicBlock* const isrOk = llvm::BasicBlock::Create(ctx.context,"dl_isrok",fn);
            llvm::BasicBlock* const isrDone = llvm::BasicBlock::Create(ctx.context,"dl_isrdone",fn);
            static_cast<void>(ctx.builder.CreateCondBr(
                ctx.builder.CreateICmpNE(isr,llvm::Constant::getNullValue(ptrT(ctx))),isrOk,isrDone));
            ctx.builder.SetInsertPoint(isrOk);
            emitReadValListElements(ctx,isr,ilAlloca,innerElemTn,fn,"dl_il");
            static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{isr}));
            static_cast<void>(ctx.builder.CreateBr(isrDone));
            ctx.builder.SetInsertPoint(isrDone);
            llvm::Value* const ilVal = ctx.builder.CreateLoad(innerListTy,ilAlloca,"ilval");
            ListImpl::push(ctx,heap,ilVal);
        }
    } else {
        llvm::Value* const elem = emitReadArrElem(ctx,reader,vk,idx,elemTn);
        ListImpl::push(ctx,heap,elem);
    }
    llvm::Value* const ni=ctx.builder.CreateAdd(idx,ctx.builder.getInt32(1),"ni");
    idx->addIncoming(ni,ctx.builder.GetInsertBlock());
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(le);
    static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{reader}));
    static_cast<void>(ctx.builder.CreateRet(heap));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ─── emitDeserializeMap ───────────────────────────────────────────────────────
static llvm::Function* emitDeserializeMap(CompilerContext& ctx,
                                          const std::string& mapTn){
    std::string fnName = "__aiml_deser_"+sanitize(mapTn);
    if(auto* const f=ctx.module().getFunction(fnName); f != nullptr) { return f; }
    std::string keyTn = mapKeyTn(mapTn);
    std::string valTn = mapValTn(mapTn);
    const bool intKey = (keyTn != "string");
    llvm::Type* const keyTy = intKey ? i32T(ctx) : ctx.getLLVMType("string");
    llvm::Type* const valTy = ctx.getLLVMType(valTn);
    llvm::StructType* const mapTy = MapImpl::getMapStructType(ctx,keyTy,valTy);

    auto savedIP = ctx.builder.saveIP();
    auto* const ft = llvm::FunctionType::get(ptrT(ctx),{i8pT(ctx)},false);
    auto* fn = llvm::Function::Create(ft,llvm::Function::InternalLinkage,fnName,ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->setName("json");
    auto* const entry = llvm::BasicBlock::Create(ctx.context,"entry",fn);
    ctx.builder.SetInsertPoint(entry);

    llvm::Value* const reader = ctx.builder.CreateCall(gJrParse(ctx),{fn->getArg(0)},"r");
    // spec/61 §5 (memV3): a map value is a refcounted HANDLE (see the list case).
    llvm::Value* heap = nullptr;
    if(ctx.memV3 && ctx.isMemV3ContainerHandle(mapTn)){
        heap = ctx.builder.CreateCall(ctx.getFunction("aiml_map_handle_new",ptrT(ctx),{}),{},"hp");
    } else {
        llvm::Function* const mallocFn = ctx.getFunction("malloc",ptrT(ctx),{szT(ctx)});
        const uint64_t msz = ctx.module().getDataLayout().getTypeAllocSize(mapTy);
        heap = ctx.builder.CreateCall(mallocFn,{ctx.getSizeConst(msz)},"hp");
    }
    MapImpl::initMap(ctx,heap,keyTy,valTy,8);

    llvm::Value* const ek  = ctx.builder.CreateGlobalString("entries","ek");
    llvm::Value* const cnt = ctx.builder.CreateCall(gJrMapCount(ctx),{reader,ek},"cnt");

    llvm::BasicBlock* const ph = ctx.builder.GetInsertBlock();
    llvm::BasicBlock* const lc = llvm::BasicBlock::Create(ctx.context,"lc",fn);
    llvm::BasicBlock* const lb = llvm::BasicBlock::Create(ctx.context,"lb",fn);
    llvm::BasicBlock* const le = llvm::BasicBlock::Create(ctx.context,"le",fn);
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(lc);
    llvm::PHINode* idx = ctx.builder.CreatePHI(i32T(ctx),2,"i");
    idx->addIncoming(ctx.builder.getInt32(0),ph);
    static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSLT(idx,cnt),lb,le));
    ctx.builder.SetInsertPoint(lb);
    llvm::Value* kv = nullptr;
    // aiml_jr_map_key / _val_str return OWNED heap dups; MapImpl::put DUPS string key/value into
    // map-owned storage (§8) → free the reader's dup after put.
    llvm::Function* const decf = ctx.getFunction("aiml_str_decref",ctx.builder.getVoidTy(),{i8pT(ctx)});
    llvm::Value* keyDup = nullptr;
    if(intKey){
        keyDup = ctx.builder.CreateCall(gJrMapKey(ctx),{reader,ek,idx},"ks");
        llvm::Function* const atoiFn = ctx.getFunction("atoi",i32T(ctx),{i8pT(ctx)});
        kv = ctx.builder.CreateCall(atoiFn,{keyDup},"k");
    } else {
        kv = ctx.builder.CreateCall(gJrMapKey(ctx),{reader,ek,idx},"k");
    }
    llvm::Value* vv = nullptr;
    if(valTn=="string")        { vv=ctx.builder.CreateCall(gJrMapValStr(ctx),{reader,ek,idx},"v"); }
    else if(valTn=="i64"||valTn=="u64") { vv=ctx.builder.CreateCall(gJrMapValI64(ctx),{reader,ek,idx},"v"); }
    else if(valTn=="f32")      { vv=ctx.builder.CreateCall(gJrMapValF32(ctx),{reader,ek,idx},"v"); }
    else if(valTn=="f64")      { vv=ctx.builder.CreateCall(gJrMapValF64(ctx),{reader,ek,idx},"v"); }
    else                       { vv=ctx.builder.CreateCall(gJrMapValI32(ctx),{reader,ek,idx},"v"); }
    MapImpl::put(ctx,heap,kv,vv,mapTy,valTn=="string");
    if(intKey && keyDup != nullptr) { static_cast<void>(ctx.builder.CreateCall(decf,{keyDup})); }
    else if(!intKey)     { static_cast<void>(ctx.builder.CreateCall(decf,{kv})); } else {
        // No other case.
    }
    if(valTn=="string")  { static_cast<void>(ctx.builder.CreateCall(decf,{vv})); }
    llvm::Value* const ni=ctx.builder.CreateAdd(idx,ctx.builder.getInt32(1),"ni");
    idx->addIncoming(ni,ctx.builder.GetInsertBlock());
    static_cast<void>(ctx.builder.CreateBr(lc));
    ctx.builder.SetInsertPoint(le);
    static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{reader}));
    static_cast<void>(ctx.builder.CreateRet(heap));

    ctx.builder.restoreIP(savedIP);
    return fn;
}

// ─── Public API ───────────────────────────────────────────────────────────────

// Returns true if t is a primitive or enum (i.e. serializable as a JSON scalar).
static bool isScalarSerializable(CompilerContext& ctx, const std::string& t){
    return isPrimitive(t) || ctx.enums.count(t) > 0;
}

// ─── Union (spec/78 §6) ───────────────────────────────────────────────────────
// A union value is a heap box { i32 tag, i8* payload }.  It serialises as the
// active variant's object with a readable "__type" discriminator (F78-7):
// {"__type":"Circle","rad":2.0}.  Deserialisation maps that string to the tag
// once via a strcmp chain at the parse boundary (the only string→type step, F78-3)
// and rebuilds the box.  Every variant is a model, so each reuses the struct
// serializer / deserializer.

// Write "__type":"Variant" + the active variant's fields into an already-open
// writer object.  `boxPtr` must be non-null.
static void emitWriteUnionBody(CompilerContext& ctx, llvm::Value* writer,
                               llvm::Value* boxPtr, const std::string& unionName){
    const CompilerContext::UnionInfo* const ui = ctx.unionInfoFor(unionName);
    if(ui == nullptr) { return; }
    llvm::StructType* const boxTy = ctx.getUnionBoxType();
    llvm::Value* const tagPtr = ctx.builder.CreateStructGEP(boxTy, boxPtr, 0, "u_tagp");
    llvm::Value* const tag = ctx.builder.CreateLoad(i32T(ctx), tagPtr, "u_tag");
    llvm::Value* const payPtr = ctx.builder.CreateStructGEP(boxTy, boxPtr, 1, "u_payp");
    llvm::Value* const payload = ctx.builder.CreateLoad(ptrT(ctx), payPtr, "u_pay");

    llvm::Function* const pfn = ctx.builder.GetInsertBlock()->getParent();
    llvm::BasicBlock* const endBB = llvm::BasicBlock::Create(ctx.context, unionName+"_wu_end", pfn);
    llvm::BasicBlock* const defBB = llvm::BasicBlock::Create(ctx.context, unionName+"_wu_def", pfn);
    llvm::SwitchInst* const sw = ctx.builder.CreateSwitch(tag, defBB, static_cast<unsigned>(ui->types.size()));
    llvm::Value* const typeKey = ctx.builder.CreateGlobalString("__type", "u_tk");
    for(const std::string& t : ui->types){
        auto bit = ui->byType.find(t);
        if(bit == ui->byType.end()) { continue; }
        llvm::BasicBlock* const cb = llvm::BasicBlock::Create(ctx.context, unionName+"_wu_"+t, pfn);
        sw->addCase(ctx.builder.getInt32(bit->second), cb);
        ctx.builder.SetInsertPoint(cb);
        llvm::Value* const tv = ctx.builder.CreateGlobalString(t, "u_tv_"+t);
        static_cast<void>(ctx.builder.CreateCall(gJwSetStr(ctx), {writer, typeKey, tv}));
        emitWriteStructFields(ctx, writer, payload, t);
        static_cast<void>(ctx.builder.CreateBr(endBB));
    }
    ctx.builder.SetInsertPoint(defBB);
    static_cast<void>(ctx.builder.CreateBr(endBB));
    ctx.builder.SetInsertPoint(endBB);
}

// Build a union box from a reader positioned at the union object.  Reads "__type",
// matches it to a variant (strcmp chain), deserialises that variant model into a
// refcounted shell, and sets tag + payload.  Unknown "__type" → box stays {0,null}.
static llvm::Value* emitReadUnionFromReader(CompilerContext& ctx, llvm::Value* reader,
                                            const std::string& unionName, llvm::Function* pfn){
    const CompilerContext::UnionInfo* const ui = ctx.unionInfoFor(unionName);
    if(ui == nullptr) { return llvm::Constant::getNullValue(ptrT(ctx)); }
    llvm::StructType* const boxTy = ctx.getUnionBoxType();
    const uint64_t boxSize = ctx.module().getDataLayout().getTypeAllocSize(boxTy);
    llvm::Function* const callocFn = ctx.getFunction("calloc", ptrT(ctx), {szT(ctx), szT(ctx)});
    llvm::Value* const box = ctx.builder.CreateCall(callocFn,
        {llvm::ConstantInt::get(szT(ctx),1), llvm::ConstantInt::get(szT(ctx),boxSize)}, "u_box");
    llvm::Value* const typeKey = ctx.builder.CreateGlobalString("__type", "u_rk");
    llvm::Value* const def = ctx.builder.CreateGlobalString("", "u_rdef");
    llvm::Value* const typeStr = ctx.builder.CreateCall(gJrStrd(ctx), {reader, typeKey, def}, "u_ts");
    llvm::Function* const strcmpFn = ctx.getFunction("strcmp", i32T(ctx), {i8pT(ctx), i8pT(ctx)});
    llvm::BasicBlock* const doneBB = llvm::BasicBlock::Create(ctx.context, unionName+"_ru_done", pfn);
    for(const std::string& t : ui->types){
        auto bit = ui->byType.find(t);
        if(bit == ui->byType.end() || ctx.classes.count(t)==0 || ctx.classes[t].type==nullptr) { continue; }
        llvm::BasicBlock* const matchBB = llvm::BasicBlock::Create(ctx.context, unionName+"_ru_"+t, pfn);
        llvm::BasicBlock* const nextBB  = llvm::BasicBlock::Create(ctx.context, unionName+"_ru_n_"+t, pfn);
        llvm::Value* const tv = ctx.builder.CreateGlobalString(t, "u_rtv_"+t);
        llvm::Value* const cmp = ctx.builder.CreateCall(strcmpFn, {typeStr, tv}, "u_cmp");
        static_cast<void>(ctx.builder.CreateCondBr(
            ctx.builder.CreateICmpEQ(cmp, ctx.builder.getInt32(0)), matchBB, nextBB));
        ctx.builder.SetInsertPoint(matchBB);
        auto& ci = ctx.classes[t];
        const uint64_t subSz = (ci.padded_size > 0) ? static_cast<uint64_t>(ci.padded_size)
                                 : ctx.module().getDataLayout().getTypeAllocSize(ci.type);
        // Plain-allocate the variant model (zeroed), matching union construction (visitNewExpr
        // calloc's the box payload with no MODL header) so the scope-drop / model-field free
        // releases it correctly (AIML_TD_UNION → mem_release, not a refcount decref).
        llvm::Value* const obj = ctx.builder.CreateCall(callocFn,
            {llvm::ConstantInt::get(szT(ctx),1), llvm::ConstantInt::get(szT(ctx),subSz)}, "u_obj");
        emitDeserStructFields(ctx, reader, obj, t, pfn);
        llvm::Value* const tagPtr = ctx.builder.CreateStructGEP(boxTy, box, 0, "u_rtagp");
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(bit->second), tagPtr));
        llvm::Value* const payPtr = ctx.builder.CreateStructGEP(boxTy, box, 1, "u_rpayp");
        static_cast<void>(ctx.builder.CreateStore(obj, payPtr));
        static_cast<void>(ctx.builder.CreateBr(doneBB));
        ctx.builder.SetInsertPoint(nextBB);
    }
    static_cast<void>(ctx.builder.CreateBr(doneBB));
    ctx.builder.SetInsertPoint(doneBB);
    if(ctx.lifetimeDropsEnabled){   // __type is an owned strdup from the reader
        llvm::Function* const dref = ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8pT(ctx)});
        static_cast<void>(ctx.builder.CreateCall(dref, { typeStr }));
    }
    return box;
}

// Top-level sys.serialize(union): {"__type":…,fields} (or "{}" for a null box).
static llvm::Function* emitSerializeUnion(CompilerContext& ctx, const std::string& unionName){
    const std::string fnName = "__aiml_ser_union_"+unionName;
    if(auto* const f=ctx.module().getFunction(fnName); f != nullptr) { return f; }
    if(ctx.unionInfoFor(unionName) == nullptr) { return nullptr; }
    auto savedIP = ctx.builder.saveIP();
    auto* const ft = llvm::FunctionType::get(i8pT(ctx),{ptrT(ctx)},false);
    auto* fn = llvm::Function::Create(ft,llvm::Function::InternalLinkage,fnName,ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->setName("box");
    auto* const entry = llvm::BasicBlock::Create(ctx.context,"entry",fn);
    ctx.builder.SetInsertPoint(entry);
    llvm::Value* const box = fn->getArg(0);
    llvm::Value* const writer = ctx.builder.CreateCall(gJwNew(ctx),{},"w");
    llvm::BasicBlock* const bodyBB = llvm::BasicBlock::Create(ctx.context,"body",fn);
    llvm::BasicBlock* const doneBB = llvm::BasicBlock::Create(ctx.context,"done",fn);
    llvm::Value* const isNull = ctx.builder.CreateICmpEQ(box, llvm::Constant::getNullValue(ptrT(ctx)),"boxnull");
    static_cast<void>(ctx.builder.CreateCondBr(isNull, doneBB, bodyBB));
    ctx.builder.SetInsertPoint(bodyBB);
    emitWriteUnionBody(ctx, writer, box, unionName);
    static_cast<void>(ctx.builder.CreateBr(doneBB));
    ctx.builder.SetInsertPoint(doneBB);
    llvm::Value* const result = ctx.builder.CreateCall(gJwDone(ctx),{writer},"json");
    static_cast<void>(ctx.builder.CreateRet(result));
    ctx.builder.restoreIP(savedIP);
    return fn;
}

// Top-level sys.deserialize(ptr<Union>, json).
static llvm::Function* emitDeserializeUnion(CompilerContext& ctx, const std::string& unionName){
    const std::string fnName = "__aiml_deser_union_"+unionName;
    if(auto* const f=ctx.module().getFunction(fnName); f != nullptr) { return f; }
    if(ctx.unionInfoFor(unionName) == nullptr) { return nullptr; }
    auto savedIP = ctx.builder.saveIP();
    auto* const ft = llvm::FunctionType::get(ptrT(ctx),{i8pT(ctx)},false);
    auto* fn = llvm::Function::Create(ft,llvm::Function::InternalLinkage,fnName,ctx.module());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->setName("json");
    auto* const entry = llvm::BasicBlock::Create(ctx.context,"entry",fn);
    ctx.builder.SetInsertPoint(entry);
    llvm::Value* const reader = ctx.builder.CreateCall(gJrParse(ctx),{fn->getArg(0)},"r");
    llvm::Value* const box = emitReadUnionFromReader(ctx, reader, unionName, fn);
    static_cast<void>(ctx.builder.CreateCall(gJrFree(ctx),{reader}));
    static_cast<void>(ctx.builder.CreateRet(box));
    ctx.builder.restoreIP(savedIP);
    return fn;
}

bool isSerializable(CompilerContext& ctx, const std::string& typeName){
    if(isPrimitive(typeName)) { return true; }
    if(ctx.enums.count(typeName) != 0) { return true; }
    if(ctx.isUnionType(typeName)){
        const CompilerContext::UnionInfo* const ui = ctx.unionInfoFor(typeName);
        if(ui == nullptr) { return false; }
        for(const std::string& t : ui->types){ if(!isSerializable(ctx, t)) { return false; } }
        return true;
    }
    if(typeName=="any"||typeName=="Code"||
       typeName=="lock"||typeName=="thread_handle") { return false; }
    if(typeName.rfind("chan<",0)==0) { return false; }
    if(typeName.rfind("hashmap<",0)==0) { return false; }
    if(typeName=="file_handle"||typeName=="process") { return false; }
    if(isPtrType(typeName)) { return isSerializable(ctx,ptrInner(typeName)); }
    if(isRefType(typeName)) { return isSerializable(ctx,refInner(typeName)); }
    if(isListType(typeName)){
        // Fully recursive: list<list<Struct>>, list<list<list<T>>>, etc. all supported.
        return isSerializable(ctx, listElem(typeName));
    }
    if(isMapType(typeName)){
        // Supported map key types: string, primitive integers, enums.
        // Complex keys (lists, structs, float) are not supported.
        std::string kt = mapKeyTn(typeName);
        const bool keyOk = (kt == "string") || ctx.enums.count(kt) > 0 ||
                     kt=="i8"||kt=="u8"||kt=="i16"||kt=="u16"||
                     kt=="i32"||kt=="u32"||kt=="i64"||kt=="u64";
        if(!keyOk) { return false; }
        // Map value serialization only handles scalar types (primitive/enum) and string.
        std::string vt = mapValTn(typeName);
        return !vt.empty() && isScalarSerializable(ctx, vt);
    }
    // buffer<T>: binary path uses raw memcpy — only safe for primitive element types.
    if(typeName.rfind("buffer<",0)==0 && typeName.back()=='>'){
        std::string et = typeName.substr(7, typeName.size()-8);
        static const std::set<std::string> POD{
            "i8","u8","i16","u16","i32","u32","i64","u64","f32","f64","bool"};
        return POD.count(et) > 0;
    }
    if(ctx.classes.count(typeName) != 0){
        for(auto& [n,m]:ctx.classes[typeName].members) {
            if(!isSerializable(ctx,m.typeName)) { return false; }
        }
        return true;
    }
    return false;
}

llvm::Value* serialize(CompilerContext& ctx, llvm::Value* val,
                       const std::string& typeName, llvm::Value* stylePtr){
    llvm::Value* json = nullptr;
    // spec/61 §7: track whether `json` is a FRESH OWNED rc-string (aiml_jw_done from a compound
    // struct/list/map) so it is registered as an owned string temp below — else the serialized JSON
    // leaks per call (HTTP /servers.json `set list_json = sys.serialize(lst)`, leak_probes/round3 §3).
    // Only the compound paths are marked: the `string` branch is a passthrough (borrow, must NOT be
    // registered) and the scalar *ToString paths are handled by their own managed-string lifetime.
    bool jsonOwned = false;

    // Enums → plain integer string
    if(ctx.enums.count(typeName) != 0) {
        json = StringUtils::intToString(ctx,val);
    }

    // Primitives → plain string
    else if(typeName=="string") { json = val; }
    else if(typeName=="i64"||typeName=="u64") { json = StringUtils::int64ToString(ctx,val); }
    else if(typeName=="f32") { json = StringUtils::floatToString(ctx,val); }
    else if(typeName=="f64") { json = StringUtils::doubleToString(ctx,val); }
    else if(typeName=="bool") { json = StringUtils::boolToString(ctx,val); }
    else if(typeName=="i8"||typeName=="u8"||typeName=="i16"||typeName=="u16"||
       typeName=="i32"||typeName=="u32"){
        if(!val->getType()->isIntegerTy(32)) {
            val=ctx.builder.CreateIntCast(val,i32T(ctx),true,"ic");
        }
        json = StringUtils::intToString(ctx,val);
    }

    // Compound types — val is a raw pointer (alloca / heap struct)
    else if(ctx.classes.count(typeName) != 0){
        llvm::Function* const fn=emitSerializeStruct(ctx,typeName);
        if (fn != nullptr) { json = ctx.builder.CreateCall(fn,{val},"ser_r"); jsonOwned = true; }
        else { json = ctx.builder.CreateGlobalString("{}"); }
    }
    else if(isListType(typeName)){
        llvm::Function* const fn=emitSerializeList(ctx,typeName);
        if (fn != nullptr) { json = ctx.builder.CreateCall(fn,{val},"ser_r"); jsonOwned = true; }
        else { json = ctx.builder.CreateGlobalString("{}"); }
    }
    else if(isMapType(typeName)){
        llvm::Function* const fn=emitSerializeMap(ctx,typeName);
        if (fn != nullptr) { json = ctx.builder.CreateCall(fn,{val},"ser_r"); jsonOwned = true; }
        else { json = ctx.builder.CreateGlobalString("{}"); }
    }
    // Union value — val is the heap box pointer (spec/78 §6).
    else if(const std::string un = unionInnerOf(ctx, typeName); !un.empty()){
        llvm::Function* const fn=emitSerializeUnion(ctx,un);
        if (fn != nullptr) { json = ctx.builder.CreateCall(fn,{val},"ser_r"); jsonOwned = true; }
        else { json = ctx.builder.CreateGlobalString("{}"); }
    } else {
        // No other case.
    }

    if(json == nullptr) { json = ctx.builder.CreateGlobalString("(unsupported)"); }

    if (stylePtr != nullptr) {
        auto* const prettyPtr = ctx.builder.CreateStructGEP(ctx.getLLVMType("JsonStyle"), stylePtr, 0, "jsonstyle_pretty_ptr");
        auto* const indentPtr = ctx.builder.CreateStructGEP(ctx.getLLVMType("JsonStyle"), stylePtr, 1, "jsonstyle_indent_ptr");
        auto* const newlinePtr = ctx.builder.CreateStructGEP(ctx.getLLVMType("JsonStyle"), stylePtr, 2, "jsonstyle_newline_ptr");
        llvm::Value* const prettyVal = ctx.builder.CreateLoad(i32T(ctx), prettyPtr, "jsonstyle_pretty");
        llvm::Value* const indentVal = ctx.builder.CreateLoad(i8pT(ctx), indentPtr, "jsonstyle_indent");
        llvm::Value* const newlineVal = ctx.builder.CreateLoad(i8pT(ctx), newlinePtr, "jsonstyle_newline");
        auto* const barePtr = ctx.builder.CreateStructGEP(ctx.getLLVMType("JsonStyle"), stylePtr, 3, "jsonstyle_bare_ptr");
        llvm::Value* const bareVal = ctx.builder.CreateLoad(i32T(ctx), barePtr, "jsonstyle_bare");   // spec/29 §5.2a
        auto* const leanPtr = ctx.builder.CreateStructGEP(ctx.getLLVMType("JsonStyle"), stylePtr, 4, "jsonstyle_lean_ptr");
        llvm::Value* const leanVal = ctx.builder.CreateLoad(i32T(ctx), leanPtr, "jsonstyle_skip_empty"); // spec/29 §5.2c
        // aiml_json_style_format returns a FRESH owned rc-string and does NOT free its input, so an
        // owned compound `json` would leak here — release it before replacing (the styled result is
        // itself owned → stays registered below).
        llvm::Value* const styled = ctx.builder.CreateCall(gJsonStyleFmt(ctx), {json, prettyVal, indentVal, newlineVal, bareVal, leanVal}, "ser_style");
        if (jsonOwned && ctx.lifetimeDropsEnabled) {
            llvm::Function* const dref = ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8pT(ctx)});
            static_cast<void>(ctx.builder.CreateCall(dref, { json }));
        }
        json = styled;
        jsonOwned = true;
    }

    // spec/61 §7: register a fresh owned JSON rc-string as an owned string temp so a consuming
    // decl/set MOVES it (one drop) and a transient is decref'd at stmt end — else it leaks (round3 §3).
    if (jsonOwned && ctx.lifetimeDropsEnabled && !ctx.stmtTempStack.empty()) {
        AIML::AST::aimlTrackStringTemp(ctx, json);
    }
    return json;
}

llvm::Value* deserialize(CompilerContext& ctx, llvm::Value* jsonStr,
                         const std::string& typeName){
    llvm::Type* const i8p = i8pT(ctx);
    llvm::Type* const i32 = i32T(ctx);
    llvm::Type* const i64 = i64T(ctx);
    llvm::Type* const f64 = f64T(ctx);

    // Primitives from plain string
    if(typeName=="string") { return jsonStr; }
    if(typeName=="bool"){
        llvm::Function* const strcmpFn=ctx.getFunction("strcmp",i32,{i8p,i8p});
        llvm::Value* const ts=ctx.builder.CreateGlobalString("true","ts");
        llvm::Value* const cmp=ctx.builder.CreateCall(strcmpFn,{jsonStr,ts},"cmp");
        return ctx.builder.CreateICmpEQ(cmp,ctx.builder.getInt32(0),"bv");
    }
    if(typeName=="i64"||typeName=="u64"){
        llvm::Function* const fn=ctx.getFunction("atoll",i64,{i8p});
        return ctx.builder.CreateCall(fn,{jsonStr},"iv");
    }
    if(typeName=="f32"){
        llvm::Function* const fn=ctx.getFunction("atof",f64,{i8p});
        llvm::Value* const d=ctx.builder.CreateCall(fn,{jsonStr},"dv");
        return ctx.builder.CreateFPTrunc(d,f32T(ctx),"fv");
    }
    if(typeName=="f64"){
        llvm::Function* const fn=ctx.getFunction("atof",f64,{i8p});
        return ctx.builder.CreateCall(fn,{jsonStr},"dv");
    }
    if(isPrimitive(typeName)||ctx.enums.count(typeName) != 0){
        llvm::Function* const fn=ctx.getFunction("atoi",i32,{i8p});
        return ctx.builder.CreateCall(fn,{jsonStr},"iv");
    }

    // Compound types
    if(ctx.classes.count(typeName) != 0){
        llvm::Function* const fn=emitDeserializeStruct(ctx,typeName);
        if(fn == nullptr) { return llvm::Constant::getNullValue(ptrT(ctx)); }
        return ctx.builder.CreateCall(fn,{jsonStr},"deser_r");
    }
    if(isListType(typeName)){
        llvm::Function* const fn=emitDeserializeList(ctx,typeName);
        if(fn == nullptr) { return llvm::Constant::getNullValue(ptrT(ctx)); }
        return ctx.builder.CreateCall(fn,{jsonStr},"deser_r");
    }
    if(isMapType(typeName)){
        llvm::Function* const fn=emitDeserializeMap(ctx,typeName);
        if(fn == nullptr) { return llvm::Constant::getNullValue(ptrT(ctx)); }
        return ctx.builder.CreateCall(fn,{jsonStr},"deser_r");
    }
    // Union — returns the heap box pointer (spec/78 §6).
    if(const std::string un = unionInnerOf(ctx, typeName); !un.empty()){
        llvm::Function* const fn=emitDeserializeUnion(ctx,un);
        if(fn == nullptr) { return llvm::Constant::getNullValue(ptrT(ctx)); }
        return ctx.builder.CreateCall(fn,{jsonStr},"deser_r");
    }

    return llvm::Constant::getNullValue(i8p);
}

} // namespace SerializeImpl
