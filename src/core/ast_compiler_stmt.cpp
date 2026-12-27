#include "ast_compiler.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "llvm_compat.h"
#include "list_impl.h"
#include "collection_vocab.h"
#include "map_impl.h"
#include "buffer_impl.h"
#include "chan_impl.h"
#include "hashmap_impl.h"
#include "string_utils.h"
#include <algorithm>
#include <iostream>
#include <cstdlib>   // std::getenv (AIML_SIZETRACE)
#include <cstddef>
#include <set>
#include <vector>
#include <llvm/TargetParser/Triple.h>

namespace AIML {
namespace AST {

// Defined further below; the decl path needs it to initialise
// a derived form from a base value (spec/15).
static bool modelIsAncestor(CompilerContext& ctx, std::string derived, const std::string& base);

namespace {

// ── AIML_SIZETRACE (compile-time gated) ──────────────────────────────────────
// The compiler reads AIML_SIZETRACE once (comma-separated function-name tokens,
// or "*"/"all") and instruments only matching functions.  Matching is
// substring-based, so a token like "collect_owned" also matches a mangled
// "CardService_collect_owned".  Emits an aiml_sizetrace() call per traced symbol
// (variable decl / assignment / call result) printing size + address + type.
static bool sizetrace_active(const std::string& fname) {
    static bool inited = false;
    static bool all = false;
    static std::vector<std::string> tokens;
    if (!inited) {
        inited = true;
        const char* const env = std::getenv("AIML_SIZETRACE");
        if (env != nullptr && *env != 0) {
            std::string v(env);
            if (v == "*" || v == "all") { all = true; }
            else {
                size_t pos = 0;
                while (pos <= v.size()) {
                    size_t c = v.find(',', pos); if (c == std::string::npos) { c = v.size(); }
                    std::string t = v.substr(pos, c - pos);
                    const size_t s = t.find_first_not_of(" \t");
                    const size_t e = t.find_last_not_of(" \t");
                    if (s != std::string::npos) { tokens.push_back(t.substr(s, e - s + 1)); }
                    pos = c + 1;
                }
            }
        }
    }
    if (all) { return true; }
    if (fname.empty()) { return false; }
    for (auto& t : tokens) { if (!t.empty() && fname.find(t) != std::string::npos) { return true; } }
    return false;
}

// Emit aiml_sizetrace(fname, sym, type, size, addr) for symName's current
// symbol-table entry.  No-op if it has no alloca/element type (e.g. a global or
// a decl that errored out).  size = compile-time DataLayout alloc-size;
// addr = runtime storage pointer.
static void emitSizeTrace(CompilerContext& ctx, const std::string& symName) {
    auto it = ctx.symbol_table.find(symName);
    if (it != ctx.symbol_table.end()) {
        auto& s = it->second;
        if (s.ir_alloca_inst != nullptr && s.ir_element_type != nullptr) {
            llvm::Value* const allocaV = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(s.ir_alloca_inst));
            llvm::Type*  const elemTy  = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(s.ir_element_type));
            if (allocaV != nullptr && elemTy != nullptr) {
                const uint64_t size = ctx.module().getDataLayout().getTypeAllocSize(elemTy);
                std::string typeStr = s.typeName.empty() ? "?" : s.typeName;

                llvm::PointerType* const i8p  = ctx.builder.getInt8Ty()->getPointerTo();
                llvm::Type*        const i64t = ctx.builder.getInt64Ty();
                llvm::FunctionCallee fn = ctx.module().getOrInsertFunction(
                    "aiml_sizetrace",
                    llvm::FunctionType::get(ctx.builder.getVoidTy(), {i8p, i8p, i8p, i64t, i8p}, false));
                llvm::Value* const fnameV = ctx.builder.CreateGlobalString(ctx.currentFunctionName, "sz_fn");
                llvm::Value* const symV   = ctx.builder.CreateGlobalString(symName, "sz_sym");
                llvm::Value* const typeV  = ctx.builder.CreateGlobalString(typeStr, "sz_ty");
                llvm::Value* const sizeV  = llvm::ConstantInt::get(i64t, size);
                llvm::Value* const addrV  = ctx.builder.CreatePointerCast(allocaV, i8p, "sz_addr");
                static_cast<void>(ctx.builder.CreateCall(fn, {fnameV, symV, typeV, sizeV, addrV}));
            }
        }
    }
}

// Detects `decl: [name, T, { call: [fn, ...] }]` or `set: [target, { call: [fn, ...] }]`
// where `fn` has a void return type.  Storing a void value into a typed location
// produces malformed IR (LLVM's getPrefTypeAlignment recurses to stack overflow
// on the resulting type ring — see crash on tests/test_import_toplevel_order
// during the libraryMode source-order debugging session 2026-06-04).
//
// Returns true (and logs an error) when the call's target resolves to a void
// function in this module.  Unresolved (non-LLVM) names and method/namespace
// calls fall through silently — they have their own typing rules.
// The bare type name behind a declared type: `ref<T>` / `ptr<T>` / `shared<T>` → `T`.
static std::string bareTypeName(const std::string& tn) {
    for (const char* w : {"ref<", "ptr<", "shared<"}) {
        const size_t n = aiml::rt::str_length(w);
        if (tn.size() > n + 1 && tn.rfind(w, 0) == 0 && tn.back() == '>') {
            return tn.substr(n, tn.size() - n - 1);
        }
    }
    return tn;
}

// The class a dotted call's receiver belongs to, as far as it can be resolved here:
//   "this"        → the class being compiled
//   "this.member" → the declared type of that member
//   "local"       → the declared type of that local or parameter
//   "local.member"→ the declared type of that member
// Empty when it cannot be told (an expression, an unknown name, a namespace).
static std::string receiverClassOf(CompilerContext& ctx, const std::string& baseIn) {
    if (baseIn.empty()) { return ""; }
    // The call keeps the source spelling, so a method on the current object arrives as `<`
    // or `<.member`, not as `this`/`this.member`.
    std::string base = baseIn;
    if (base == "<") { base = "this"; }
    else if (base.rfind("<.", 0) == 0) { base = "this." + base.substr(2); } else {
        // No other case.
    }
    auto memberType = [&](const std::string& cls, const std::string& mem) -> std::string {
        auto ci = ctx.classes.find(cls);
        if (ci == ctx.classes.end()) {
            auto qi = ctx.classes.find(ctx.qualify(cls));
            if (qi == ctx.classes.end()) { return ""; }
            ci = qi;
        }
        auto mi = ci->second.members.find(mem);
        return mi == ci->second.members.end() ? "" : bareTypeName(mi->second.typeName);
    };
    const size_t dot = base.find('.');
    const std::string head = dot == std::string::npos ? base : base.substr(0, dot);
    const std::string rest = dot == std::string::npos ? ""   : base.substr(dot + 1);
    std::string headClass;
    if (head == "this") {
        headClass = ctx.currentClassKey();
    } else {
        auto sym = ctx.symbol_table.find(head);
        if (sym == ctx.symbol_table.end()) { return ""; }
        headClass = bareTypeName(sym->second.typeName);
    }
    if (headClass.empty()) { return ""; }
    if (rest.empty()) { return headClass; }
    // Only one further step is resolved; a deeper path falls through to the loose check.
    if (rest.find('.') != std::string::npos) { return ""; }
    return memberType(headClass, rest);
}

bool rejectVoidCallInit(CompilerContext& ctx, Expr* initExpr,
                        const std::string& targetDesc,
                        const YAML::Node& srcNode) {
    auto* const call = dynamic_cast<CallExpr*>(initExpr);
    if (call == nullptr) { return false; }
    // Method/namespace calls are routed through different visit handlers;
    // their typing is checked elsewhere.  Only catch the direct-call form.
    if (call->functionName.find('.') != std::string::npos) {
        // A METHOD or namespace call.  Its type rules live
        // elsewhere — here it only matters that it does not return void when
        // its value is to be stored.  A method name known in THIS unit
        // is therefore checked; everything else falls through as before
        // (a builtin has no llvm::Function under that name).
        //
        // Reason: without this check a void value lands in a typed
        // slot, and LLVM later crashes in getPrefTypeAlignment instead of
        // reporting something (measured 2026-10-12 on the cosmos RunsScreen).
        const std::string base = call->functionName.substr(0, call->functionName.rfind('.'));
        const std::string meth = call->functionName.substr(call->functionName.rfind('.') + 1);

        // A method lives in ctx.functions under `<Class>_<method>`, NOT under its bare name.
        // Looking it up bare therefore never matched and the check fell through — the void
        // value reached a typed slot and LLVM blew the stack in getPrefTypeAlignment with no
        // diagnostic at all (reported from cai 2026-11-03: `decl: [wert, Wert,
        // { call: [<.werte.fertig, …] }]` against a `fertig` that had lost its `return:`).
        // `io.open`, `sys.exe`, `compress.zim_open`, … — a NAMESPACE function, not a method.
        // `<`/`<.x` is always the current object, never a namespace.
        const std::string head = base.substr(0, base.find('.'));
        if (head != "<" && head != "this" && ctx.namespaces.count(head) != 0) { return false; }

        llvm::Function* mfn = nullptr;
        const std::string cls = receiverClassOf(ctx, base);
        if (!cls.empty()) {
            auto fit = ctx.functions.find(cls + "_" + meth);
            if (fit == ctx.functions.end() || fit->second.func == nullptr) {
                // Also try the qualified class name (a namespaced class).
                fit = ctx.functions.find(ctx.qualify(cls) + "_" + meth);
            }
            if (fit != ctx.functions.end() && fit->second.func != nullptr) { mfn = fit->second.func; }
        }
        // No guessing: unless the receiver resolved to a class whose method this is, say
        // nothing.  An earlier version fell back on the method NAME across the unit when the
        // receiver was unknown, which made `decl: [handle, file_handle, { call: [io.open, …] }]`
        // a hard error the moment any class happened to have a void method called `open` —
        // io.open returns a file_handle (spec/23).  A namespace call is not a method call and
        // has its own typing; a missed case is a crash we already fixed for the common shape,
        // a wrong rejection stops a build that was fine.
        if (mfn == nullptr || !mfn->getReturnType()->isVoidTy()) { return false; }
        LOG_ERROR(ctx.fmtLoc(srcNode) + targetDesc +
            " from a void-returning method '" + call->functionName +
            "()' — void values cannot be stored into a typed location. (spec/49 §12)");
        return true;
    }
    llvm::Function* fn = ctx.module().getFunction(call->functionName);
    if (fn == nullptr) {
        // Try qualified name (current namespace).
        fn = ctx.module().getFunction(ctx.qualify(call->functionName));
    }
    if (fn == nullptr) { return false; }
    if (!fn->getReturnType()->isVoidTy()) { return false; }
    LOG_ERROR(ctx.fmtLoc(srcNode) + targetDesc +
        " from a void-returning call '" + call->functionName +
        "()' — void values cannot be stored into a typed location. " +
        "Add `return: <T>` + a `- return: ...` to '" + call->functionName +
        "', or use an explicit `- call: [" + call->functionName +
        ", ...]` statement (no init). (spec/49 §12)");
    return true;
}

// spec/23: `sys.env` (property or call) into anything but a map<string:string>.  Its map
// handle used to land in the slot as it was: a string printed as garbage, an i32 read 0.
bool rejectSysEnvInit(CompilerContext& ctx, Expr* initExpr, const std::string& targetType,
                      const std::string& targetDesc, const YAML::Node& srcNode) {
    auto* const call = dynamic_cast<CallExpr*>(initExpr);
    auto* const var = dynamic_cast<VariableExpr*>(initExpr);
    const bool isEnv = (call != nullptr && call->functionName == "sys.env") || (var != nullptr && var->name == "sys.env");
    if (!isEnv || targetType.empty()) { return false; }
    std::string bare;
    for (const char c : targetType) { if (c != ' ') { bare += c; } }
    if (bare == "map<string:string>") { return false; }
    LOG_ERROR(ctx.fmtLoc(srcNode) + targetDesc + " from sys.env.  " + kSysEnvHint);
    return true;
}
}  // namespace

namespace {
void coerceOrStoreFieldDefault(CompilerContext& ctx,
                               llvm::Value* targetPtr,
                               const CompilerContext::StructMember& member,
                               llvm::Value* initVal) {
    if (targetPtr == nullptr || initVal == nullptr) { return; }

    llvm::Type* const targetTy = member.type;
    llvm::Value* storeVal = initVal;

    if (member.typeName == "path" && storeVal->getType()->isPointerTy()) {
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Function* const internFn = ctx.getFunction("aiml_path_intern", i8p, {i8p});
        storeVal = ctx.builder.CreateCall(internFn, {storeVal}, "path_default_init");
    }

    // spec/61: a STRING member with a literal default stores a raw .rodata pointer, which drops-on's
    // aiml_ser_free_decoded then decref's → segfault (reading the literal's `-8` header). Dup it into
    // a refcounted, decref-safe string. Mirrors the initClassContainerMembers m.initValue path.
    if (member.typeName == "string" && storeVal->getType()->isPointerTy()) {
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Function* const dupFn = ctx.getFunction("aiml_str_dup", i8p, {i8p});
        storeVal = ctx.builder.CreateCall(dupFn, { storeVal }, "str_default_dup");
    }

    const bool copyByMemcpy =
        (member.typeName.find("buffer<") == 0) ||
        (member.typeName.find("list<") == 0) ||
        (member.typeName.find("map<") == 0) ||
        (targetTy != nullptr && targetTy->isStructTy() && storeVal->getType()->isPointerTy());

    if (copyByMemcpy) {
        const uint64_t structSize = ctx.module().getDataLayout().getTypeAllocSize(targetTy);
        llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
        llvm::Function* const memcpyFunc = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
        static_cast<void>(ctx.builder.CreateCall(memcpyFunc, {
            targetPtr,
            storeVal,
            ctx.getSizeConst(structSize)
        }));
        return;
    }

    if (targetTy != nullptr && targetTy != storeVal->getType()) {
        if (targetTy->isIntegerTy() && storeVal->getType()->isIntegerTy()) {
            const uint32_t dstBits = targetTy->getIntegerBitWidth();
            const uint32_t srcBits = storeVal->getType()->getIntegerBitWidth();
            if (dstBits < srcBits) {
                storeVal = ctx.builder.CreateTrunc(storeVal, targetTy, "default_trunc");
            }
            else if (srcBits == 1) {
                storeVal = ctx.builder.CreateZExt(storeVal, targetTy, "default_zext_bool");
            }
            else {
                storeVal = ctx.builder.CreateSExt(storeVal, targetTy, "default_sext");
            }
        } else if (targetTy->isFloatingPointTy() && storeVal->getType()->isIntegerTy()) {
            storeVal = ctx.builder.CreateSIToFP(storeVal, targetTy, "default_int_to_fp");
        } else if (targetTy->isIntegerTy() && storeVal->getType()->isFloatingPointTy()) {
            storeVal = coerceFloatToIntegral(ctx, storeVal, targetTy, member.typeName);
        } else if (targetTy->isFloatingPointTy() && storeVal->getType()->isFloatingPointTy()) {
            storeVal = ctx.builder.CreateFPCast(storeVal, targetTy, "default_fp_cast");
        } else {
            // No other case.
        }
    }

    static_cast<void>(ctx.builder.CreateStore(storeVal, targetPtr));
}
}

// Slots survive compile-time consume/release: ownership is represented by a zero
// value at runtime, so a pad remains correct on all incoming paths.
static void emitScopeDrop(CompilerContext& ctx, const CompilerContext::ScopeDrop& it);
static void resetTemp(CompilerContext& ctx, const CompilerContext::StatementTemp& temp) {
    static_cast<void>(ctx.builder.CreateStore(llvm::Constant::getNullValue(temp.storedType), temp.drop.addr));
}
static void addTempResetPoint(CompilerContext& ctx) {
    if (ctx.lifetimeDropsEnabled && !ctx.statementTemps.empty() && ctx.builder.GetInsertBlock() != nullptr) {
        auto& frame = ctx.statementTemps.back();
        auto* marker = ctx.builder.CreateCall(aiml_llvm::intrinsic(&ctx.module(), llvm::Intrinsic::donothing));
        frame.resetPoints.push_back(marker);
        llvm::IRBuilderBase::InsertPointGuard guard(ctx.builder);
        ctx.builder.SetInsertPoint(marker);
        for (const auto& temp : frame.temps) { resetTemp(ctx, temp); }
    }
}
static void registerStatementTemp(CompilerContext& ctx, llvm::Value* value,
                                  llvm::Value* stored, CompilerContext::ScopeDrop drop) {
    if (!ctx.lifetimeDropsEnabled || value == nullptr || stored == nullptr || ctx.statementTemps.empty()) { return; }
    auto& frame = ctx.statementTemps.back();
    if (frame.function != ctx.builder.GetInsertBlock()->getParent()) { return; }
    for (const auto& temp : frame.temps) { if (temp.value == value) { return; } }
    auto* const slot = ctx.createEntryAlloca(stored->getType(), "statement_temp");
    drop.addr = slot;
    CompilerContext::StatementTemp temp{value, stored->getType(), drop};
    {
        llvm::IRBuilderBase::InsertPointGuard guard(ctx.builder);
        for (auto* marker : frame.resetPoints) {
            ctx.builder.SetInsertPoint(marker);
            resetTemp(ctx, temp);
        }
    }
    static_cast<void>(ctx.builder.CreateStore(stored, slot));
    frame.temps.push_back(temp);
}
static bool consumeStatementTemp(CompilerContext& ctx, const llvm::Value* value, bool release) {
    if (!ctx.lifetimeDropsEnabled || ctx.builder.GetInsertBlock() == nullptr) { return false; }
    for (auto& frame : ctx.statementTemps) {
        if (frame.function != ctx.builder.GetInsertBlock()->getParent()) { continue; }
        for (auto& temp : frame.temps) { if (temp.value == value) {
            if (release) { emitScopeDrop(ctx, temp.drop); }
            resetTemp(ctx, temp);
            return true;
        } }
    }
    return false;
}
void aimlTrackStringTemp(CompilerContext& ctx, llvm::Value* value) {
    if (value != nullptr && !ctx.stmtTempStack.empty()) {
        auto& values = ctx.stmtTempStack.back();
        if (std::find(values.begin(), values.end(), value) == values.end()) {
            values.push_back(value);
            CompilerContext::ScopeDrop drop;
            drop.kind = 1;
            drop.managedStringSlot = true;
            registerStatementTemp(ctx, value, value, drop);
        }
    }
}
void Compiler::trackCallArgument(Expr* expression, IRValue* value) {
    if (value == nullptr || !ctx.memV3 || !ctx.lifetimeDropsEnabled) { return; }
    auto* const raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(value));
    CompilerContext::ScopeDrop drop;
    auto resource = (dynamic_cast<CallExpr*>(expression)) != nullptr ? glOperandType(expression) : "";
    if (resource == "gl_buffer" || resource == "gl_vao") {
        drop.kind = resource == "gl_buffer" ? 20 : 21;
        registerStatementTemp(ctx, raw, raw, drop);
        return;
    }
    auto type = ownedContainerCallType(expression);
    bool handle_drop = !type.empty();
    if (handle_drop) { handle_drop = makeHandleDrop(type, nullptr, drop); }
    if (handle_drop) {
        registerStatementTemp(ctx, raw, raw, drop);
        return;
    }
    type = ownedModelCallType(expression);
    if (!type.empty()) {
        auto& ci = ctx.classes.at(type);
        drop.kind = 0;
        drop.serNodes = ci.serNodesVar;
        drop.serNodesCount = ci.serNodesCount;
        auto* stored = raw;
        if (raw->getType()->isPointerTy()) { stored = ctx.builder.CreateLoad(ci.type, raw, "temp_model_value"); }
        registerStatementTemp(ctx, raw, stored, drop);
        return;
    }
    if (auto* const call = dynamic_cast<CallExpr*>(expression); call != nullptr) {
        auto sig = resolveCallSignature(call->functionName);
        if (sig.valid && sig.ownsReturn) { type = sig.returnType; }
    } else if (auto* const alloc = dynamic_cast<NewExpr*>(expression); alloc != nullptr) {
        type = ctx.isRefcountModel(alloc->typeName) ? alloc->typeName
            : ctx.isRefcountModel(ctx.deserializeTargetType) ? ctx.deserializeTargetType
            : "ptr<" + alloc->typeName + ">";
    } else {
        // No other case.
    }
    const bool unique = type.rfind("ptr<", 0) == 0 && type.back() == '>';
    const bool shared = type.rfind("shared<", 0) == 0 && type.back() == '>';
    std::string bare = unique ? type.substr(4, type.size() - 5)
        : shared ? type.substr(7, type.size() - 8) : type;
    auto iface = ctx.interfaces.find(bare);
    if (unique && iface != ctx.interfaces.end() && raw->getType()->isStructTy()) {
        drop.kind = 5;
        drop.fatPtrType = raw->getType();
        drop.ifaceMethodCount = iface->second.methods.size();
        registerStatementTemp(ctx, raw, raw, drop);
        return;
    }
    auto ci = ctx.classes.find(bare);
    if (ci == ctx.classes.end() || ci->second.isBuiltin || !raw->getType()->isPointerTy()
        || ctx.classGroupContainers.count(bare) != 0 || ctx.cascadeClasses.count(bare) != 0) { return; }
    if (unique) { drop.kind = 4; }
    else if (shared || ctx.isRefcountModel(type)) { drop.kind = 7; }
    else { return; }
    drop.serNodes = ci->second.serNodesVar;
    drop.serNodesCount = ci->second.serNodesCount;
    registerStatementTemp(ctx, raw, raw, drop);
}
void Compiler::transferCallArgumentTemps(const ResolvedCallSignature& signature,
                                         const std::vector<IRValue*>& values) {
    for (size_t i = 0; i < values.size() && i < signature.parameterTypes.size(); ++i) {
        const auto& type = signature.parameterTypes[i];
        if (!ctx.isOwnedBoxReturn(type)) { continue; }
        // The callee owns unique boxes from the instant the call is entered,
        // including when it throws. Earlier-argument pads still own this slot.
        static_cast<void>(consumeStatementTemp(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(values[i])), false));
    }
}
void Compiler::finishCallArguments(CallExpr* call, const std::vector<IRValue*>& values) {
    for (size_t i = values.size(); i-- > 0;) {
        auto* const raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(values[i]));
        // Strings have always lived through the full statement; bindings and
        // string consumers use consumeStringTemp to adopt that reference.
        bool stringTemp = false;
        for (const auto& frame : ctx.stmtTempStack) {
            if (std::find(frame.begin(), frame.end(), raw) != frame.end()) { stringTemp = true; }
        }
        if (!stringTemp) {
            if (consumeStatementTemp(ctx, raw, true)) { continue; }
        }
        auto type = ownedContainerCallType(call->args[i].get());
        if (!type.empty()) { releaseContainerHandle(raw, type); }
        type = ownedModelCallType(call->args[i].get());
        if (!type.empty()) { releaseModelValue(raw, type); }
    }
}

void Compiler::consumeStringTemp(const llvm::Value* v) {
    if (v != nullptr) {
        static_cast<void>(consumeStatementTemp(ctx, v, false));
        for (auto& frame : ctx.stmtTempStack) {
            for (size_t i = 0; i < frame.size(); ) {
                if (frame[i] == v) { frame.erase(frame.begin() + static_cast<long>(i)); }
                else { ++i; }
            }
        }
    }
}

// spec/61 §7: is `v` an OWNED string temp (a fresh interpolation/producer result in the current
// statement's temp list)? Such a value is MOVED into a managed string slot (stored as-is); anything
// else assigned into a managed slot is a BORROW that is DUPLICATED. Query BEFORE consumeStringTemp.
static bool inStringTempStack(CompilerContext& ctx, const llvm::Value* v) {
    if (v == nullptr) { return false; }
    for (auto& frame : ctx.stmtTempStack) {
        for (llvm::Value* t : frame) {
            if (t == v) { return true; }
        }
    }
    return false;
}

// spec/61 (T1c): decref + clear the current statement's owned-string temps NOW (at the current
// insert point). Used after an if/while CONDITION is evaluated: a condition interpolation temp
// (e.g. `if has_texture("@art:${hsh}")`) must be freed on every path, including a branch that
// terminates (return/break) before the per-statement decref loop in visitStatement would run.
static void decrefCurrentStmtTemps(CompilerContext& ctx) {
    if (ctx.lifetimeDropsEnabled && !ctx.stmtTempStack.empty()) {
        auto* const bb = static_cast<llvm::BasicBlock*>(ctx.ir_gen->unwrapBlock(ctx.ir_gen->getInsertBlock()));
        if (bb != nullptr && aiml_llvm::terminator(bb) == nullptr) {
            if (!ctx.statementTemps.empty()) {
                for (auto it = ctx.statementTemps.back().temps.rbegin(); it != ctx.statementTemps.back().temps.rend(); ++it) {
                    emitScopeDrop(ctx, it->drop);
                    resetTemp(ctx, *it);
                }
            }
            ctx.stmtTempStack.back().clear();
        }
    }
}
static void traceSymbolTarget(CompilerContext& ctx, const char* phase, const std::string& target);
// spec/61 §7 KILL-SWITCH: the managed string-local model (dup-on-copy + assign_copy/move +
// null-slot-on-move + all-strings-owned) is DISABLED pending a fix for an open-match double-free
// (OpenLobbyHandler → nick_for path) the sanitizer probes don't cover. false → the compiler falls
// back to the T1/T1b/T1c behaviour. MUST match kManagedStringLocals in ownership_analyzer.cpp.
static constexpr bool kManagedStringLocals = true;
static bool isManagedStringLocalSym(const Symbol& s);  // spec/61 §7 (defined below)

void Compiler::visitStatement(Stmt* stmt) {
    if (stmt->sourceLine > 0) { ctx.currentLine = stmt->sourceLine; ctx.currentColumn = stmt->sourceColumn; }
    ctx.stmtTempStack.emplace_back();   // spec/61: per-statement owned-string-temp frame
    ctx.statementTemps.emplace_back();
    if (ctx.builder.GetInsertBlock() != nullptr) {
        ctx.statementTemps.back().function = ctx.builder.GetInsertBlock()->getParent();
    }
    addTempResetPoint(ctx);
    {   // spec/61 §9.3: only drops bound before this statement are released on unwind
        std::set<llvm::Value*> snap;
        for (auto& fr : ctx.cleanupStack) { for (auto& d : fr) { snap.insert(d.addr); } }
        ctx.stmtDropSnapshot.push_back(std::move(snap));
        ctx.stmtStack.push_back(stmt);
    }
    if (const auto decl = dynamic_cast<DeclStmt*>(stmt); decl != nullptr) {
        visitDeclStmt(decl);
        if (sizetrace_active(ctx.currentFunctionName)) { emitSizeTrace(ctx, decl->varName); }
    }
    else if (const auto setStmt = dynamic_cast<SetStmt*>(stmt); setStmt != nullptr) {
        traceSymbolTarget(ctx, "BEFORE_SET", setStmt->target);
        visitSetStmt(setStmt);
        traceSymbolTarget(ctx, "SET", setStmt->target);
        if (sizetrace_active(ctx.currentFunctionName)) { emitSizeTrace(ctx, setStmt->target); }
    }
    else if (const auto exprStmt = dynamic_cast<ExprStmt*>(stmt); exprStmt != nullptr) { visitExprStmt(exprStmt); }
    else if (const auto retStmt = dynamic_cast<RetStmt*>(stmt); retStmt != nullptr) { visitRetStmt(retStmt); }
    else if (const auto blockStmt = dynamic_cast<BlockStmt*>(stmt); blockStmt != nullptr) { visitBlockStmt(blockStmt); }
    else if (const auto ifStmt = dynamic_cast<IfStmt*>(stmt); ifStmt != nullptr) { visitIfStmt(ifStmt); }
    else if (const auto whileStmt = dynamic_cast<WhileStmt*>(stmt); whileStmt != nullptr) { visitWhileStmt(whileStmt); }
    else if (const auto tryStmt = dynamic_cast<TryStmt*>(stmt); tryStmt != nullptr) { visitTry(tryStmt); }
    else if (const auto throwStmt = dynamic_cast<ThrowStmt*>(stmt); throwStmt != nullptr) { visitThrow(throwStmt); }
    else if (const auto idxStmt = dynamic_cast<IdxStmt*>(stmt); idxStmt != nullptr) { visitIdxStmt(idxStmt); }
    else if (const auto storeStmt = dynamic_cast<StoreStmt*>(stmt); storeStmt != nullptr) { visitStoreStmt(storeStmt); } else {
        // No other case.
    }
    decrefCurrentStmtTemps(ctx);
    for (auto* marker : ctx.statementTemps.back().resetPoints) { static_cast<void>(marker->eraseFromParent()); }
    ctx.statementTemps.pop_back();
    if (!ctx.stmtTempStack.empty()) { ctx.stmtTempStack.pop_back(); }
    if (!ctx.stmtDropSnapshot.empty()) { ctx.stmtDropSnapshot.pop_back(); }
    if (!ctx.stmtStack.empty()) { ctx.stmtStack.pop_back(); }
}
// AIML_TRACE_SYMBOL lifetime-value tracing (defined below, used by decl/set/drop).
static bool aimlTraceSymbol(const std::string& name);
static void emitSymbolValueTrace(CompilerContext& ctx, const char* phase, const std::string& name,
                                 int32_t kind, const std::string& typeName, llvm::Value* addr);
// Map a declared type name to the trace "kind": 1=string, 2=list, 3=map, 0=model, -1=skip(scalar).
static int32_t aimlTraceKind(CompilerContext& ctx, const std::string& tn) {
    if (tn == "string") { return 1; }
    if (tn.rfind("list<", 0) == 0) { return 2; }
    if (tn.rfind("map<", 0) == 0) { return 3; }
    if (ctx.classes.count(tn) != 0 && !ctx.classes[tn].isBuiltin) { return 0; }
    // owned new-box: `ptr<T>` where T is a class/model — the alloca holds a heap pointer
    // (kind 4 in emitSymbolValueTrace loads + prints it). Lets AIML_TRACE_SYMBOL follow a
    // { new: T } local's lifetime (DECL + DROP), which was previously invisible.
    if (tn.rfind("ptr<", 0) == 0 && !tn.empty() && tn.back() == '>') {
        std::string boxed = tn.substr(4, tn.size() - 5);
        if (ctx.classes.count(boxed) != 0 && !ctx.classes[boxed].isBuiltin) { return 4; }
        // ptr<Interface> fat-pointer — kind 6 loads the obj slot (field 0) + prints it, so
        // AIML_TRACE_SYMBOL can follow an owned interface box (e.g. get_base → ptr<CardBase>).
        if (ctx.interfaces.count(boxed) != 0) { return 6; }
    }
    return -1;
}

// spec/61 §5 Option B (memV3): a list<T>/cascade<X> value-local becomes a refcounted HANDLE.
// The slot holds a pointer to a heap block [rc][pad][{size,cap,data}] (pointer at the struct
// part). Fresh init → aiml_list_handle_new + initList; init from another list var → SHARE
// (incref the source's handle); { copy: L } / { clone: L } → an independent-spine handle.
// A scope-exit decref (kind 2, isListHandle) frees data + block at rc 0.
// spec/61 §5.4: classify a list element type into its runtime free kind. Mirrors the branches in
// emitListHandleDecl below (kept in sync); used by clear()/discarded-pop() so mid-lifetime element
// release agrees with the scope-drop. Does NOT compute the LLVM elem type (callers that need it
// resolve it separately).
void Compiler::classifyListElem(const std::string& elemName, int32_t& elemKind, int64_t& elemSize,
                                llvm::GlobalVariable*& serNodes, int32_t& serNodesCount) {
    // spec/61 §5.7: pointer-sized slots stride with ctx.ptrStride() (4 on wasm32),
    // never with a literal 8 — that cost the WASM client (2026-10-15).
    elemKind = 0; elemSize = ctx.ptrStride(); serNodes = nullptr; serNodesCount = 0;
    if (elemName == "string") {
        elemKind = 1; elemSize = ctx.ptrStride();
    } else if (elemName == "process") {
        elemKind = 7; elemSize = ctx.ptrStride();   // spec/23 §5.5: owned process handles
    } else if (ctx.isRefcountModel(elemName)) {
        elemKind = 3; elemSize = ctx.ptrStride();
        std::string bareElem = elemName;
        if (bareElem.rfind("shared<", 0) == 0 && bareElem.back() == '>') {
            bareElem = bareElem.substr(7, bareElem.size() - 8);
        }
        auto ci = ctx.classes.find(bareElem);
        if (ci != ctx.classes.end()) { serNodes = ci->second.serNodesVar; serNodesCount = ci->second.serNodesCount; }
    } else if (elemName.rfind("ptr<", 0) == 0 && elemName.back() == '>') {
        elemKind = 4; elemSize = ctx.ptrStride();
        std::string boxed = elemName.substr(4, elemName.size() - 5);
        if (ctx.interfaces.count(boxed) != 0) {
            elemKind = 6;
            llvm::Type* const et = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(elemName)));
            elemSize = et != nullptr ? static_cast<int64_t>(ctx.module().getDataLayout().getTypeAllocSize(et))
                          : 2 * ctx.ptrStride();   // fat pointer {obj, vtable}
            serNodesCount = static_cast<int32_t>(ctx.interfaces[boxed].methods.size());   // vtable free-slot index
        } else {
            auto ci = ctx.classes.find(boxed);
            if (ci != ctx.classes.end()) { serNodes = ci->second.serNodesVar; serNodesCount = ci->second.serNodesCount; }
        }
    } else if (ctx.memV3 && ctx.isMemV3ContainerHandle(elemName)) {
        elemKind = 5;
        elemSize = static_cast<int64_t>(ctx.module().getDataLayout().getPointerSize());
        int32_t nc = 0; serNodes = elemHandleSerNodes(elemName, nc); serNodesCount = static_cast<int32_t>(nc);
    } else {
        auto ci = ctx.classes.find(elemName);
        if (ci != ctx.classes.end() && ci->second.hasHeapFields && ci->second.serNodesVar != nullptr && ci->second.type != nullptr) {
            elemKind = 2;
            serNodes = ci->second.serNodesVar; serNodesCount = ci->second.serNodesCount;
            elemSize = static_cast<int64_t>(ctx.module().getDataLayout().getTypeAllocSize(ci->second.type));
        } else {
            elemKind = 0;
            llvm::Type* const et = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(elemName)));
            elemSize = et != nullptr ? static_cast<int64_t>(ctx.module().getDataLayout().getTypeAllocSize(et))
                          : ctx.ptrStride();
        }
    }
}

// spec/29_3 §2 / spec/61 §5.1: the copy/clone operand may be any expression, evaluated exactly once.
// A plain local yields its own slot; anything else is evaluated into a temp slot. A fresh owned call
// result (not a container accessor) is owned by the temp and released after the copy.
llvm::Value* Compiler::containerCopySource(Expr* arg, DeclStmt* decl, llvm::Value*& tempSlot, bool& tempOwned) {
    llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
    tempSlot = nullptr; tempOwned = false;
    if (auto* const av = dynamic_cast<VariableExpr*>(arg); av != nullptr) {
        if (av->name.find('.') == std::string::npos && av->name.find('<') == std::string::npos) {
            if (Symbol* const src = resolveVariable(av->name); src != nullptr) {
                return src->ir_alloca_inst != nullptr
                    ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(src->ir_alloca_inst)) : src->alloca_inst;
            }
        }
    }
    IRValue* const v = visitExpression(arg);
    llvm::Value* const h = (v != nullptr) ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v)) : nullptr;
    if (h == nullptr || !h->getType()->isPointerTy()) {
        LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "copy/clone operand of '" + decl->varName +
            "' does not evaluate to a " + decl->typeName + " (spec/29_3 §2).");
        return nullptr;
    }
    tempSlot = ctx.createEntryAlloca(i8p, "copy_src");
    static_cast<void>(ctx.builder.CreateStore(h, tempSlot));
    if (auto* const oc = dynamic_cast<CallExpr*>(arg); oc != nullptr) {
        const std::string& fn = oc->functionName;
        const size_t dp = fn.rfind('.');
        std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
        tempOwned = !(dp != std::string::npos && (sn == "get" || sn == "at" || sn == "first" || sn == "last"));
    }
    return tempSlot;
}

// spec/61 §8: container type of a user call whose result is an owning reference ("" otherwise).
static bool isContainerAccessorCall(const CompilerContext& ctx, const Expr* e, const std::string& type);
std::string Compiler::ownedContainerCallType(Expr* e) {
    auto* const ce = dynamic_cast<CallExpr*>(e);
    std::string ret_val = "";
    if (ce != nullptr && ctx.memV3) {
        auto sig = resolveCallSignature(ce->functionName);
        ret_val = sig.valid && ctx.isMemV3ContainerHandle(sig.returnType) ? sig.returnType : "";
    }
    return ret_val;
}

// Free function, or `recv.method` / `<.method` resolved through the receiver class chain.
CompilerContext::FunctionInfo* Compiler::resolveCallTarget(const std::string& functionName) {
    return resolveCallSignature(functionName).function;
}

// spec/61 §5.7: a non-accessor call yields a reference the consumer takes over (no incref).
bool Compiler::isOwningContainerCall(Expr* e, const std::string& type) {
    return (dynamic_cast<CallExpr*>(e)) != nullptr && !isContainerAccessorCall(ctx, e, type);
}

// spec/61 §8: heap value-model type of a user call whose by-value result the caller owns ("" otherwise).
std::string Compiler::ownedModelCallType(Expr* e) {
    auto* const ce = dynamic_cast<CallExpr*>(e);
    std::string ret_val = "";
    if (ce != nullptr) {
        auto sig = resolveCallSignature(ce->functionName);
        if (sig.valid && sig.ownsReturn && ctx.isOwnedValueReturn(sig.returnType)) {
            auto ci = ctx.classes.find(sig.returnType);
            ret_val = (ci != ctx.classes.end() && ci->second.serNodesVar != nullptr && ci->second.type != nullptr) ? sig.returnType : "";
        }
    }
    return ret_val;
}

// Free the heap of a value-model VALUE (struct) or of the struct a pointer addresses.
void Compiler::releaseModelValue(llvm::Value* v, const std::string& typeName) {
    if (consumeStatementTemp(ctx, v, true)) { return; }
    auto ci = ctx.classes.find(typeName);
    if (v == nullptr || !ctx.lifetimeDropsEnabled || ci == ctx.classes.end() || ci->second.serNodesVar == nullptr) { return; }
    llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
    llvm::Value* addr = v;
    if (v->getType()->isStructTy()) {
        addr = ctx.createEntryAlloca(v->getType(), "model_tmp");
        static_cast<void>(ctx.builder.CreateStore(v, addr));
    } else if (!v->getType()->isPointerTy()) { return; } else {
        // No other case.
    }
    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
        {i8p, i8p, ctx.builder.getInt32Ty()}),
        { addr, ci->second.serNodesVar, ctx.builder.getInt32(ci->second.serNodesCount) }));
}

// spec/61 class 4: an iterator<T> local passed to a user call is moved (the callee releases it).
void Compiler::moveIteratorArg(Expr* arg) {
    auto* const ve = dynamic_cast<VariableExpr*>(arg);
    if (ve != nullptr && !(ve->name.find('.') != std::string::npos) && !(ve->name.find('<') != std::string::npos)) {
        Symbol* const s = resolveVariable(ve->name);
        if (s != nullptr && s->typeName.rfind("iterator<", 0) == 0) { consumeLocalDrop(arg); }
    }
}

// spec/61 §8: an argument for an owning ptr<T> parameter is moved — a ptr<T> local/parameter is
// moved out, a fresh value passes; a borrow (&x, field, element, ref/value local, global) is rejected.
// spec/61 Class 5/4 bind of a chan / thread_handle from `rhs`: a chan from a named source co-owns it
// (retain; a call/spawn result is already owned), a thread_handle from a named source moves (source
// slot nulled). dst == nullptr (return): only a non-local chan source is retained — a returned local
// moves via consumeLocalDrop.
void Compiler::emitResourceBindTransfer(const std::string& typeName, Expr* rhs, llvm::Value* dst) {
    // spec/69: hashmap<K:V> follows the chan<T> co-ownership rules with its own retain/release.
    const bool isHashmap = HashmapImpl::isHashmapType(typeName);
    const bool isChan = isHashmap || (typeName.rfind("chan<", 0) == 0 && typeName.back() == '>');
    const char* const retainFn = isHashmap ? "aiml_hashmap_retain" : "aiml_chan_retain";
    if ((!isChan && typeName != "thread_handle" && typeName != "gl_texture" && typeName != "gl_cubemap" && typeName != "gl_timer_query" && typeName != "gl_buffer" && typeName != "gl_vao" && typeName != "process" && typeName != "zim_handle") || rhs == nullptr) { return; }
    if ((dynamic_cast<CallExpr*>(rhs)) != nullptr || (dynamic_cast<SpawnExpr*>(rhs)) != nullptr || (dynamic_cast<LiteralExpr*>(rhs)) != nullptr) { return; }
    auto* const var = dynamic_cast<VariableExpr*>(rhs);
    Symbol* const plain = (var != nullptr && var->name.find('.') == std::string::npos && var->name.find('<') == std::string::npos)
        ? resolveVariable(var->name) : nullptr;
    if ((typeName == "gl_buffer" || typeName == "gl_vao" || typeName == "process" || typeName == "zim_handle") && plain != nullptr && plain->is_param) {
        LOG_ERROR(ctx.fmtLoc() + "spec/61: cannot move a borrowed " + typeName + " into an owner");
        return;
    }
    auto* const i8p = llvm::PointerType::get(ctx.context, 0);
    if (isChan) {
        llvm::Value* ch = nullptr;
        if (dst != nullptr) { ch = ctx.builder.CreateLoad(i8p, dst, "chan_bind"); }
        else {
            if (plain != nullptr && !plain->is_param && !plain->is_global) { return; }
            std::string lt;
            IRValue* const a = emitLValueAddress(rhs, lt);
            if (a == nullptr) { return; }
            ch = ctx.builder.CreateLoad(i8p, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(a)), "chan_ret");
        }
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(retainFn, ctx.builder.getVoidTy(), {i8p}), { ch }));
        return;
    }
    if (dst == nullptr || var == nullptr || (plain != nullptr && (plain->is_param || plain->is_global))) { return; }
    std::string lt;
    IRValue* const a = emitLValueAddress(rhs, lt);
    if (a != nullptr) { static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(i8p), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(a)))); }
}
// spec/61 Class 5/4 rebind of a chan / thread_handle slot: secure the new value (retain a shared chan
// source / null a moved thread_handle source), release the old one, store.
bool Compiler::emitResourceStore(const std::string& typeName, Expr* rhs, llvm::Value* newV, llvm::Value* slot) {
    const bool isHashmap = HashmapImpl::isHashmapType(typeName);
    const bool isChan = isHashmap || (typeName.rfind("chan<", 0) == 0 && typeName.back() == '>');
    bool ret_val = false;
    if (!((!isChan && typeName != "thread_handle" && typeName != "gl_texture" && typeName != "gl_cubemap" && typeName != "gl_timer_query" && typeName != "gl_buffer" && typeName != "gl_vao" && typeName != "process" && typeName != "zim_handle")) && newV != nullptr && slot != nullptr && !(!newV->getType()->isPointerTy())) {
        auto* const i8p = llvm::PointerType::get(ctx.context, 0);
        if (isChan) {
            if (dynamic_cast<CallExpr*>(rhs) == nullptr && dynamic_cast<LiteralExpr*>(rhs) == nullptr) {
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(isHashmap ? "aiml_hashmap_retain" : "aiml_chan_retain",
                    ctx.builder.getVoidTy(), {i8p}), { newV }));
            }
        } else {
            emitResourceBindTransfer(typeName, rhs, slot);   // moved source slot → null
        }
        llvm::Value* oldV = ctx.builder.CreateLoad(i8p, slot, "res_old");
        if (typeName == "gl_buffer" || typeName == "gl_vao" || typeName == "process" || typeName == "zim_handle") {
            // Self-move has already nulled its source slot. Other aliases are not owners.
            oldV = ctx.builder.CreateSelect(ctx.builder.CreateICmpEQ(oldV, newV),
                llvm::ConstantPointerNull::get(i8p), oldV);
        }
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(isHashmap ? "aiml_hashmap_release" : isChan ? "aiml_chan_release"
            : typeName == "gl_texture" ? "aiml_gl_texture_release"
            : typeName == "gl_cubemap" ? "aiml_gl_cubemap_release"
            : typeName == "process" ? "aiml_process_release"
            : typeName == "zim_handle" ? "aiml_zim_close"
            : typeName == "gl_buffer" ? "aiml_gl_buffer_delete"
            : typeName == "gl_vao" ? "aiml_gl_vao_delete"
            : typeName == "gl_timer_query" ? "aiml_gl_timer_query_release" : "aiml_thread_handle_drop",
            ctx.builder.getVoidTy(), {i8p}), { oldV }));
        static_cast<void>(ctx.builder.CreateStore(newV, slot));
        ret_val = true;
    }
    return ret_val;
}
void Compiler::movePtrArg(Expr* arg, const std::string& paramType, const std::string& fname, const std::string& pname) {
    if (!(paramType.size() > 5 && paramType.rfind("ptr<", 0) == 0 && paramType.back() == '>')) { return; }
    std::string boxed = paramType.substr(4, paramType.size() - 5);
    auto bci = ctx.classes.find(boxed);
    const bool userBox = (ctx.interfaces.count(boxed) != 0)
        || (bci != ctx.classes.end() && !bci->second.isBuiltin && bci->second.type != nullptr
            && ctx.classGroupContainers.count(boxed) == 0 && ctx.cascadeClasses.count(boxed) == 0);
    if (!userBox || arg == nullptr) { return; }
    auto reject = [&]() {
        LOG_ERROR(ctx.fmtLoc() + "'" + fname + "': argument for parameter '" + pname + "' is a borrow, but '" + pname
            + "' is an owning ptr<T> parameter (it takes the box) — declare it ref<" + boxed + "> or pass an owned box (spec/61 §8)");
    };
    if (auto* const u = dynamic_cast<UnaryExpr*>(arg); u != nullptr) { if (u->op == "&") { reject(); } return; }
    if ((dynamic_cast<AtExpr*>(arg)) != nullptr) { reject(); return; }
    auto* const ve = dynamic_cast<VariableExpr*>(arg);
    if (ve == nullptr) { return; }   // new / producer call / literal: a fresh value is moved in
    if (ve->name == "null") { return; }
    if (ve->name.find('.') != std::string::npos || ve->name.find('<') != std::string::npos) { reject(); return; }
    Symbol* const s = resolveVariable(ve->name);
    // A name that can NOT be resolved here is typically a
    // global from an imported file (spec/21 §2.1: the file only sees
    // its own import closure).  It used to fall through this check
    // and was silently MOVED — the global was freed afterwards.  That is exactly
    // how two WASM crashes came about (2026-10-13/14: cosmos
    // `<.apply, g_live_cluster` and `<.apply_agents, g_live_agents`, both
    // compiled green).  From now on unknown means REJECTED, not allowed:
    // an ownership transfer the compiler cannot follow is
    // not one it may wave through.
    if (s == nullptr || s->is_global || s->typeName.rfind("ptr<", 0) != 0) { reject(); return; }
    // The move takes effect when the callee is entered: called after all arguments are evaluated,
    // it empties the local's slot (its drop stays and is null-safe). A throw while evaluating a
    // later argument therefore leaves the box with the caller (spec/61 §9.3).
    llvm::Value* const slot = s->ir_alloca_inst != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(s->ir_alloca_inst))
                                          : static_cast<llvm::Value*>(s->alloca_inst);
    // The STORAGE FORM decides, not the is_global flag: a real local
    // has an alloca, a global (including an imported one) has none.  The flag
    // is not set on imported globals — that is why
    // `<.apply_agents, g_live_agents` slipped through and freed the global.
    auto* const ai = llvm::dyn_cast_or_null<llvm::AllocaInst>(slot);
    if (ai == nullptr) { reject(); return; }
    static_cast<void>(ctx.builder.CreateStore(llvm::Constant::getNullValue(ai->getAllocatedType()), ai));
}

void Compiler::releaseContainerHandle(llvm::Value* handle, const std::string& typeName) {
    if (!consumeStatementTemp(ctx, handle, true) && handle != nullptr && ctx.lifetimeDropsEnabled) {
        llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* const slot = ctx.createEntryAlloca(i8p, "ctr_tmp");
        static_cast<void>(ctx.builder.CreateStore(handle, slot));
        releaseContainerCopyTemp(slot, true, typeName);
    }
}

void Compiler::releaseContainerCopyTemp(llvm::Value* tempSlot, bool tempOwned, const std::string& typeName) {
    if (tempSlot != nullptr && tempOwned) {
        llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
        int32_t nc = 0; llvm::GlobalVariable* const d = elemHandleSerNodes(typeName, nc);
        if (d != nullptr) { static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                   {i8p, i8p, ctx.builder.getInt32Ty()}), { tempSlot, d, ctx.builder.getInt32(nc) })); }
    }
}

// Type of the receiver of `a.b.c.method` (path before the last dot) via the symbol table and
// class members; "" if unknown (e.g. a namespace function).
static std::string receiverTypeName(const CompilerContext& ctx, const std::string& functionName) {
    const size_t last = functionName.rfind('.');
    if (last == std::string::npos) { return ""; }
    std::string path = functionName.substr(0, last);
    if (path.rfind("<.", 0) == 0) { path = "this." + path.substr(2); }
    size_t dot = path.find('.');
    auto it = ctx.symbol_table.find(path.substr(0, dot));
    if (it == ctx.symbol_table.end()) { return ""; }
    std::string tn = it->second.typeName;
    while (dot != std::string::npos) {
        if (tn.rfind("ptr<", 0) == 0 || tn.rfind("ref<", 0) == 0) { tn = tn.substr(4, tn.size() - 5); }
        else if (tn.rfind("shared<", 0) == 0) { tn = tn.substr(7, tn.size() - 8); } else {
            // No other case.
        }
        auto cls = ctx.classes.find(tn);
        if (cls == ctx.classes.end()) { return ""; }
        const size_t next = path.find('.', dot + 1);
        auto member = cls->second.members.find(path.substr(dot + 1, next == std::string::npos ? next : next - dot - 1));
        if (member == cls->second.members.end()) { return ""; }
        tn = member->second.typeName;
        dot = next;
    }
    return tn;
}

static bool isContainerTypeName(const std::string& tn) {
    return tn.rfind("list<", 0) == 0 || tn.rfind("map<", 0) == 0 || tn.rfind("hashmap<", 0) == 0
        || tn.rfind("cascade<", 0) == 0 || tn.rfind("array<", 0) == 0;
}

// `.get/.at/.first/.last` (short name sn) is a borrowed element access if the receiver is a
// container — regardless of whether some function with the same short name is a producer.
// Before, only ownsReturnMatches(sn) decided: if there was a method `get` with a string return anywhere
// (e.g. KnowledgeStore.get), `return: { call: [<.liste.get, i] }` counted as a fresh owned reference;
// the caller freed the borrowed string, and the list then read garbage
// (tests/test_hashmap_string_return.aiml, found by cai on 2026-10-29).
static bool isBorrowingAccessor(const CompilerContext& ctx, const std::string& functionName,
                                const std::string& sn, const std::string& type) {
    if (!(sn == "get" || sn == "at" || sn == "first" || sn == "last")) { return false; }
    if (isContainerTypeName(receiverTypeName(ctx, functionName))) { return true; }
    return !ctx.ownsReturnMatches(sn, type);
}

// spec/61 §5.7/§8: `.get/.at/.first/.last` on a container yields a BORROWED element handle; every
// other container-returning call hands the caller an owning reference (producer or not).
static bool isContainerAccessorCall(const CompilerContext& ctx, const Expr* e, const std::string& type) {
    auto* const ce = dynamic_cast<const CallExpr*>(e);
    bool ret_val = false;
    if (ce != nullptr) {
        const size_t dp = ce->functionName.rfind('.');
        if (dp != std::string::npos) {
            std::string sn = ce->functionName.substr(dp + 1);
            ret_val = isBorrowingAccessor(ctx, ce->functionName, sn, type);
        }
    }
    return ret_val;
}

void Compiler::emitListHandleDecl(DeclStmt* decl, bool isCascade) {
    auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
    llvm::Type* const i32Ty = ctx.builder.getInt32Ty();
    llvm::Type* const i64Ty = ctx.builder.getInt64Ty();

    // Element classification (mirrors the list scope-drop logic below).
    std::string elemName = isCascade ? std::string("i32")
        : decl->typeName.substr(5, decl->typeName.length() - 6);
    int32_t elemKind{}; int64_t elemSize{}; llvm::GlobalVariable* serNodes = nullptr; int32_t serNodesCount = 0;
    llvm::Type* elemTy = nullptr;
    if (elemName == "string") {
        elemKind = 1; elemSize = ctx.ptrStride();     // spec/61 §5.7
        elemTy = i8p;
    } else if (elemName == "process") {
        elemKind = 7; elemSize = ctx.ptrStride();     // spec/23 §5.5: owned process handles
        elemTy = i8p;
    } else if (ctx.isRefcountModel(elemName)) {
        elemKind = 3; elemSize = ctx.ptrStride();
        // ctx.classes is keyed by the BARE class; a memV3 `list<shared<T>>` has elemName
        // "shared<T>". Strip the wrapper so the element's serNodes are found — otherwise the
        // scope-drop's per-element decref runs with a null descriptor and never frees the
        // co-owned element at rc 0 (leak). v2 elemName is already bare → strip is a no-op.
        std::string bareElem = elemName;
        if (bareElem.rfind("shared<", 0) == 0 && bareElem.back() == '>') {
            bareElem = bareElem.substr(7, bareElem.size() - 8);
        }
        auto ci = ctx.classes.find(bareElem);
        if (ci != ctx.classes.end()) { serNodes = ci->second.serNodesVar; serNodesCount = ci->second.serNodesCount; }
        elemTy = i8p;
    } else if (elemName.rfind("ptr<", 0) == 0 && elemName.back() == '>') {
        // spec/61 §5.5 (memV3): list<ptr<T>> elements are OWNING boxes (unique owner). Scope-drop
        // deep-frees each box + fields (elemKind 4) via T's serNodes — else the boxes leaked.
        elemKind = 4; elemSize = ctx.ptrStride();
        std::string boxed = elemName.substr(4, elemName.size() - 5);
        if (ctx.interfaces.count(boxed) != 0) {
            // interface polymorphism: `list<ptr<Interface>>` elements are 16-byte fat pointers
            // {obj, vtable} (AimlFatPtr_<Iface>), NOT plain 8-byte pointers. push stores the full fat
            // pointer (16B stride), so the data buffer MUST be sized with the fat-pointer stride —
            // else the initial capacity buffer (elemTy i8p → 8B stride) overflowed and corrupted the
            // heap (realloc: invalid next size) at server boot in build_card_behaviors
            // (list<ptr<CardBehavior>>, 7 pushes). resolveType("ptr<Iface>") is the fat-ptr struct.
            // elemKind 6 (own interface box): the scope-drop strides by elemSize and frees only the
            // obj pointer (field 0) — a plain char** (8B) walk would free the vtable global at odd
            // indices (free(): invalid pointer, test_card_base_engine_api). The concrete type is
            // dynamic so there is no per-element serNodes; the obj shell is freed shallow.
            elemKind = 6;
            elemTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(elemName)));
            if (elemTy == nullptr) { elemTy = i8p; }
            elemSize = static_cast<int64_t>(ctx.module().getDataLayout().getTypeAllocSize(elemTy));
            serNodesCount = static_cast<int32_t>(ctx.interfaces[boxed].methods.size());   // vtable free-slot index
        } else {
            auto ci = ctx.classes.find(boxed);
            if (ci != ctx.classes.end()) { serNodes = ci->second.serNodesVar; serNodesCount = ci->second.serNodesCount; }
            elemTy = i8p;
        }
    } else if (ctx.memV3 && ctx.isMemV3ContainerHandle(elemName)) {
        // spec/61 §5.7 (memV3): a NESTED CONTAINER element (list<list<T>>/list<map<…>>/list<buffer>)
        // is a refcounted HANDLE (pointer stride). Scope-drop (elemKind 5) releases each element via
        // its handle-rooted descriptor (aiml_ser_free_decoded → LIST_PTR/MAP_PTR/BUFFER_PTR fre →
        // decref the inner handle, recursively freeing at its rc 0).
        elemKind = 5;
        elemSize = static_cast<int64_t>(ctx.module().getDataLayout().getPointerSize());
        int32_t nc = 0; serNodes = elemHandleSerNodes(elemName, nc); serNodesCount = static_cast<int32_t>(nc);
        elemTy = i8p;
    } else {
        auto ci = ctx.classes.find(elemName);
        if (ci != ctx.classes.end() && ci->second.hasHeapFields && ci->second.serNodesVar != nullptr && ci->second.type != nullptr) {
            elemKind = 2;
            serNodes = ci->second.serNodesVar; serNodesCount = ci->second.serNodesCount;
            elemSize = static_cast<int64_t>(ctx.module().getDataLayout().getTypeAllocSize(ci->second.type));
            elemTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(elemName)));
        } else {
            elemKind = 0;
            elemTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(elemName)));
            elemSize = elemTy != nullptr ? static_cast<int64_t>(ctx.module().getDataLayout().getTypeAllocSize(elemTy)) : 8;
        }
    }
    if (elemTy == nullptr) { elemTy = i8p; }

    // Pointer slot for the handle. A memV3 container GLOBAL (§5 storage-location invariance) already
    // owns a pointer-typed global variable (declared + is_byref_arg in the global-registration pass);
    // reuse it as the slot so the initializer's share/adopt/copy writes the global, not a fresh local
    // alloca. A local decl allocates its own slot.
    IRType* const ptrTy = ctx.ir_gen->getPointerTy();
    auto gsymIt = ctx.symbol_table.find(decl->varName);
    const bool isGlobalDecl = (gsymIt != ctx.symbol_table.end() && gsymIt->second.is_global);
    IRValue* alloca = nullptr;
    llvm::Value* slot = nullptr;
    if (isGlobalDecl) {
        alloca = gsymIt->second.ir_alloca_inst;
        slot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
        // gv is program-zero-inited (null); Phase-2 skipped its handle_new for an initialized global.
    } else {
        alloca = ctx.ir_gen->createAlloca(ptrTy, decl->varName);
        slot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), slot));
    }

    // Classify the initializer.
    Expr* const iv = decl->initialValue.get();
    bool isShareVar = false;
    bool isCopy = false;
    bool isClone = false;
    bool isShareAt = false;
    bool isAdoptExpr = false;
    if (iv != nullptr) {
        if (auto* const ve = dynamic_cast<VariableExpr*>(iv); ve != nullptr) {
            // A plain local (`a`) → resolveVariable + incref (isShareVar). A MEMBER access
            // (`obj.field`, `<.field`) is a container FIELD handle → share it via visitExpression +
            // incref (isShareAt path); resolveVariable can't resolve a dotted name → would give null
            // (decl:[loc, list<T>, mmm.tagsm] produced an empty/null list → crash on use).
            if (ve->name.find('.') != std::string::npos || ve->name.find('<') != std::string::npos) {
                isShareAt = true;
            }
            else if (ve->name.find('-') != std::string::npos) {
                // a SLICE expression (`lst-1-3`, `lst-2-`, `lst--2`) parses as a VariableExpr whose
                // name carries dashes; it returns a FRESH owned handle → adopt (no incref). Without
                // this it was misclassified isShareVar, resolveVariable("lst-1-3") failed → the local
                // stayed null → crash on first use (test_list_slice).
                isAdoptExpr = true;
            } else {
                isShareVar = true;
            }                    // decl:[b, list<T>, a] → SHARE (incref)
        } else if ((dynamic_cast<AtExpr*>(iv)) != nullptr) {
            isShareAt = true;                         // spec/61 §5.7: decl:[v, list<T>, {at:[outer,i]}]
                                                      // → the inner handle is SHARED (incref)
        } else if (auto* const ce = dynamic_cast<CallExpr*>(iv); ce != nullptr) {
            if (ce->functionName == "sys.copy")  { isCopy  = true; }
            else if (ce->functionName == "sys.clone") { isClone = true; }
            else {
                // spec/61 §5.7: a container `.get` of a NESTED-CONTAINER element returns a BORROW
                // (visitCall's memV3 container-handle branch, matching `at`) — bind it as an owning
                // alias → incref (isShareAt). Without this the scope-drop decref frees an element
                // still owned by the outer container (test_mkp_math ability_score `.effects.get`
                // double-free). `.pop`/`.take` stay MOVE (transfer) → the generic call path below.
                const auto dot = ce->functionName.rfind('.');
                std::string meth = (dot == std::string::npos) ? ce->functionName
                                                              : ce->functionName.substr(dot + 1);
                (void)meth;
                if (ctx.memV3 && ctx.isMemV3ContainerHandle(decl->typeName)
                    && isContainerAccessorCall(ctx, ce, decl->typeName)) {
                    isShareAt = true;
                }
            }
        } else {
            // No other case.
        }
    }

    llvm::Value* copyTempSlot = nullptr; bool copyTempOwned = false;
    BufferLiteralExpr* literalPush = nullptr;

    llvm::Value* handle = nullptr;
    if (isShareVar) {
        // Load the source list's handle pointer and incref (aliasing).
        auto* const ve = static_cast<VariableExpr*>(iv);
        Symbol* const src = resolveVariable(ve->name);
        if (src != nullptr) {
            llvm::Value* const srcSlot = (src->ir_alloca_inst != nullptr)
                ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(src->ir_alloca_inst))
                : src->alloca_inst;
            handle = ctx.builder.CreateLoad(i8p, srcSlot, "listh_src");
            llvm::Function* const inc = ctx.getFunction("aiml_list_handle_incref", ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(inc, { handle }));
        }
    } else if (isShareAt) {
        // spec/61 §5.7: `{at:[outer,i]}` returns the inner container's HANDLE pointer (visitAtExpr,
        // memV3 nested-container branch). Bind it as an owning alias → incref (matching the outer
        // container's decref-per-element at drop). Scope-drop below balances this incref.
        IRValue* const v = visitExpression(iv);
        handle = v != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v)) : nullptr;
        if (handle != nullptr) {
            llvm::Function* const inc = ctx.getFunction("aiml_list_handle_incref", ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(inc, { handle }));
        }
    } else if (isClone) {
        // spec/61 §5.1 (F1): `{ clone: L }` is a DEEP clone via the memoized descriptor walker.
        // The walker reads the source handle from srcSlot, allocates a fresh handle and deep-clones
        // the element DAG (shared/model/recursive elements cloned exactly once), then writes the
        // new handle into `slot`. This is the correct path for move-only (ptr<T>) elements: each
        // element is an independent owner, so the two containers never double-free.
        auto* const ce = static_cast<CallExpr*>(iv);
        llvm::Value* const srcSlot = ce->args.empty() ? nullptr : containerCopySource(ce->args[0].get(), decl, copyTempSlot, copyTempOwned);
        if (srcSlot != nullptr) { emitContainerCloneDeep(slot, srcSlot, decl->typeName); }
        releaseContainerCopyTemp(copyTempSlot, copyTempOwned, decl->typeName);
        handle = nullptr;   // emitContainerCloneDeep wrote `slot` directly
    } else if (isCopy) {
        // spec/61 §10: shallow `{ copy: L }` of a container whose element is MOVE-ONLY (ptr<T>,
        // a unique owner) is a compile error — pointer-copying a unique owner would give two
        // containers that each free the same object (double free). Use `{ clone: L }` (deep).
        if (elemName.rfind("ptr<", 0) == 0) {
            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "shallow copy of list<" + elemName +
                ">: the element type is move-only (a unique owner) — {copy} would duplicate one "
                "owner into two containers (double free). Use {clone} (deep) instead (§10/§5.1).");
        }
        // { copy: L } → independent-spine handle with a SHALLOW element copy. For scalar/string
        // elements copy and clone coincide (fresh data buffer; strings shared).
        auto* const ce = static_cast<CallExpr*>(iv);
        llvm::Value* const srcSlot = ce->args.empty() ? nullptr : containerCopySource(ce->args[0].get(), decl, copyTempSlot, copyTempOwned);
        llvm::Value* const srcHandle = srcSlot != nullptr ? ctx.builder.CreateLoad(i8p, srcSlot, "listh_copysrc") : nullptr;
        llvm::Function* const cp = ctx.getFunction("aiml_list_handle_copy", i8p, {i8p, i64Ty, i32Ty});
        handle = ctx.builder.CreateCall(cp, { srcHandle != nullptr ? srcHandle
                                              : llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)),
                                              ctx.builder.getInt64(elemSize),
                                              ctx.builder.getInt32(elemKind) }, "listh_copy");
        if (elemKind == 2 && serNodes != nullptr) {   // inline value models: member-wise share (§5.1)
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_list_retain_elems", ctx.builder.getVoidTy(),
                {i8p, i64Ty, i8p, i32Ty}), { handle, ctx.builder.getInt64(elemSize), serNodes, ctx.builder.getInt32(serNodesCount) }));
        }
        releaseContainerCopyTemp(copyTempSlot, copyTempOwned, decl->typeName);
    } else if (isAdoptExpr) {
        // spec/61 §5: a slice expression returns a FRESH owned handle (aiml_list_handle_new inside
        // ListImpl::slice) → adopt the pointer directly, no incref.
        IRValue* const v = visitExpression(iv);
        handle = v != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v)) : nullptr;
    } else if (iv != nullptr && (dynamic_cast<CallExpr*>(iv)) != nullptr) {
        // spec/61 §5 (memV3): init from a call that RETURNS a list → the callee handed us a handle
        // (moved). Use it directly; no fresh alloc, no incref (we own the returned rc).
        ctx.deserializeTargetType = decl->typeName;   // lets builtins (db.query) check the target type
        IRValue* const cv = visitExpression(iv);
        ctx.deserializeTargetType.clear();
        handle = cv != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(cv)) : nullptr;
    } else {
        // Fresh empty list: new handle + initList on the heap struct.
        llvm::Function* const nw = ctx.getFunction("aiml_list_handle_new", i8p, {});
        handle = ctx.builder.CreateCall(nw, {}, "listh_new");
        ListImpl::initList(ctx, handle, elemTy, 4);
        // spec/10 list literal `[v1, v2, ...]`: one push per element, converted to the element
        // type (spec/13). Was silently dropped → an empty list.
        auto* const listLit = dynamic_cast<BufferLiteralExpr*>(iv);
        if (listLit != nullptr && !listLit->elements.empty()) {
            if (elemTy == nullptr || !(elemTy->isIntegerTy() || elemTy->isFloatingPointTy())) {
                literalPush = listLit;   // other element types: one `push` call each, after the symbol exists
            } else {
                for (auto& elem : listLit->elements) {
                    IRValue* const ev = visitExpression(elem.get());
                    if (ev == nullptr) { continue; }
                    llvm::Value* v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(ev));
                    llvm::Type* const vt = v->getType();
                    if (elemTy->isIntegerTy() && vt->isIntegerTy() && vt != elemTy) {
                        v = ctx.builder.CreateSExtOrTrunc(v, elemTy, "llit_v");
                    }
                    else if (elemTy->isIntegerTy() && vt->isFloatingPointTy()) {
                        v = ctx.builder.CreateFPToSI(v, elemTy, "llit_v");
                    }
                    else if (elemTy->isFloatingPointTy() && vt->isIntegerTy()) {
                        v = ctx.builder.CreateSIToFP(v, elemTy, "llit_v");
                    }
                    else if (elemTy->isFloatingPointTy() && vt->isFloatingPointTy() && vt != elemTy) {
                        v = ctx.builder.CreateFPCast(v, elemTy, "llit_v");
                    } else {
                        // no other case
                    }
                    ListImpl::push(ctx, handle, v);
                }
            }
        }
    }
    if (handle != nullptr) { static_cast<void>(ctx.builder.CreateStore(handle, slot)); }

    // Register the symbol as a by-ref handle: reads/methods deref once (is_byref_arg path),
    // then load/GEP the {size,cap,data} struct.
    Symbol sym;
    sym.ir_alloca_inst  = alloca;
    sym.ir_type         = ptrTy;
    sym.ir_element_type = ctx.ir_gen->wrapType(ListImpl::getListStructType(ctx));
    sym.typeName        = decl->typeName;
    sym.is_const        = decl->is_const;
    sym.is_volatile     = decl->is_volatile;
    sym.lifetime        = decl->lifetime;
    sym.is_byref_arg    = true;
    sym.is_global       = isGlobalDecl;   // preserve global storage class (slot IS the global var)
    const OwnershipId declOid = (ctx.ownershipPlan != nullptr && ctx.ownershipPlan->declarations.count(decl) != 0)
        ? ctx.ownershipPlan->declarations.at(decl) : NoOwnership;
    sym.ownershipId     = declOid;
    ctx.symbol_table[decl->varName] = sym;

    // Scope-exit decref (unless persistent). Every list local owns exactly one handle ref
    // (fresh alloc, incref'd share, or fresh copy) → one decref balances it. A GLOBAL is not
    // function-scoped — it lives for the whole program (like the OFF-path inline global, which was
    // never scope-dropped either), so no scope-drop is registered for it.
    if (!isGlobalDecl && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled && !ctx.cleanupStack.empty()) {
        CompilerContext::ScopeDrop sd;
        sd.addr = slot;
        sd.kind = 2;
        sd.isListHandle = true;
        sd.elemKind = elemKind;
        sd.elemSize = elemSize;
        sd.serNodes = serNodes;
        sd.serNodesCount = serNodesCount;
        sd.ownershipId = declOid;
        sd.debugName = decl->varName; sd.debugType = decl->typeName;
        ctx.cleanupStack.back().push_back(sd);
    }
    // spec/10 list literal of strings/models/…: the elements enter exactly like `push` (spec/61 ownership)
    if (literalPush != nullptr) {
        for (auto& elem : literalPush->elements) {
            CallExpr push(decl->varName + ".push");
            push.sourceNode = decl->sourceNode;
            push.args.push_back(std::move(elem));
            static_cast<void>(visitCall(&push));
        }
        literalPush->elements.clear();
    }
}

// spec/61 §5 Option B (memV3): a map<K:V> value-local becomes a refcounted HANDLE, mirroring the
// list-handle path. Fresh init → aiml_map_handle_new + initMap; init from another map var → SHARE
// (incref); { copy: M } → independent-spine map; scope-exit decref (kind 3, isListHandle→map).
// spec/61 §5: key/value release classification of a map<K:V> handle (copy + drop descriptors).
void Compiler::classifyMapKV(const std::string& kName, const std::string& vName, llvm::Type* kTy, llvm::Type* vTyRaw,
                             int32_t& keyKind, int64_t& keyStride, int32_t& valKind, int64_t& valStride,
                             llvm::GlobalVariable*& valNodes, int32_t& valNodesCount) {
    llvm::DataLayout dl(ctx.module().getDataLayout());
    keyKind = (kName == "string") ? 1 : 0;
    keyStride = (kName == "string") ? ctx.ptrStride() : static_cast<int64_t>(dl.getTypeAllocSize(kTy));   // spec/61 §5.7: target pointer
    valNodes = nullptr; valNodesCount = 0;
    if (vName == "string") { valKind = 1; valStride = ctx.ptrStride(); }
    else if (ctx.isMemV3ContainerHandle(vName)) { valKind = 4; valStride = static_cast<int64_t>(dl.getPointerSize()); }
    else if (vName.rfind("ptr<", 0) == 0 && vName.back() == '>' && ctx.interfaces.count(vName.substr(4, vName.size() - 5)) != 0) {
        valKind = 6; valStride = static_cast<int64_t>(dl.getTypeAllocSize(vTyRaw));   // fat pointer
        valNodesCount = static_cast<int32_t>(ctx.interfaces[vName.substr(4, vName.size() - 5)].methods.size());
    }
    else if (vName.rfind("ptr<", 0) == 0 && vName.back() == '>' && ctx.classes.count(vName.substr(4, vName.size() - 5)) != 0
             && ctx.classGroupContainers.count(vName.substr(4, vName.size() - 5)) == 0
             && ctx.cascadeClasses.count(vName.substr(4, vName.size() - 5)) == 0) {
        // owning box value: drop frees fields + shell (valKind 5)
        valKind = 5; valStride = static_cast<int64_t>(dl.getPointerSize());
        auto bci = ctx.classes.find(vName.substr(4, vName.size() - 5));
        if (bci->second.hasHeapFields && bci->second.serNodesVar != nullptr) { valNodes = bci->second.serNodesVar; valNodesCount = bci->second.serNodesCount; }
    }
    else if (ctx.isRefcountModel(vName)) {
        valKind = 3; valStride = ctx.ptrStride();
        // Bare-class key: a memV3 map<K:shared<V>> has vName "shared<V>" (see emitListHandleDecl).
        std::string bareVal = vName;
        if (bareVal.rfind("shared<", 0) == 0 && bareVal.back() == '>') {
            bareVal = bareVal.substr(7, bareVal.size() - 8);
        }
        auto ci = ctx.classes.find(bareVal);
        if (ci != ctx.classes.end()) { valNodes = ci->second.serNodesVar; valNodesCount = ci->second.serNodesCount; }
    } else {
        auto ci = ctx.classes.find(vName);
        if (ci != ctx.classes.end() && ci->second.hasHeapFields && ci->second.serNodesVar != nullptr && ci->second.type != nullptr) {
            valKind = 2; valNodes = ci->second.serNodesVar; valNodesCount = ci->second.serNodesCount;
            valStride = static_cast<int64_t>(dl.getTypeAllocSize(ci->second.type));
        } else {
            valKind = 0; valStride = static_cast<int64_t>(dl.getTypeAllocSize(vTyRaw));
        }
    }

}

// spec/61 §8: release descriptor of a container handle held in `slot` (list/cascade/map/buffer).
bool Compiler::makeHandleDrop(const std::string& type, llvm::Value* slot, CompilerContext::ScopeDrop& sd) {
    sd = CompilerContext::ScopeDrop{};
    sd.addr = slot;
    sd.isListHandle = true;
    sd.debugType = type;
    bool ret_val{};
    if (type == "buffer" || type.rfind("buffer<", 0) == 0) {
        sd.kind = 8;
        ret_val = true;
    } else {
        if (type.rfind("list<", 0) == 0 || type.rfind("cascade<", 0) == 0) {
            std::string en = type.rfind("cascade<", 0) == 0 ? "i32" : type.substr(5, type.size() - 6);
            sd.kind = 2;
            classifyListElem(en, sd.elemKind, sd.elemSize, sd.serNodes, sd.serNodesCount);
            ret_val = true;
        } else {
            if (type.rfind("map<", 0) == 0) {
                auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                std::string inner = type.substr(4, type.size() - 5);
                const size_t colon = inner.find(':');
                std::string kName = (colon == std::string::npos) ? inner : inner.substr(0, colon);
                std::string vName = (colon == std::string::npos) ? std::string("i32") : inner.substr(colon + 1);
                llvm::Type* kTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(kName)));
                llvm::Type* vTyRaw = (ctx.isRefcountModel(vName) || ctx.isMemV3ContainerHandle(vName))
                    ? i8p : static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(vName)));
                if (kTy == nullptr) { kTy = ctx.builder.getInt32Ty(); }
                if (vTyRaw == nullptr) { vTyRaw = ctx.builder.getInt32Ty(); }
                sd.kind = 3;
                classifyMapKV(kName, vName, kTy, vTyRaw, sd.keyKind, sd.keyStride, sd.elemKind, sd.elemSize,
                              sd.serNodes, sd.serNodesCount);
                ret_val = true;
            } else {
                ret_val = false;
            }
        }
    }
    return ret_val;
}

void Compiler::emitMapHandleDecl(DeclStmt* decl) {
    auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
    llvm::Type* const i32Ty = ctx.builder.getInt32Ty();
    llvm::Type* const i64Ty = ctx.builder.getInt64Ty();

    // Parse map<K:V>.
    std::string inner = decl->typeName.substr(4, decl->typeName.length() - 5);
    const size_t colon = inner.find(':');
    std::string kName = (colon == std::string::npos) ? inner : inner.substr(0, colon);
    std::string vName = (colon == std::string::npos) ? std::string("i32") : inner.substr(colon + 1);
    llvm::Type* kTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(kName)));
    // spec/61 §5.7: a nested container value is a HANDLE slot (pointer stride), like a refcount model.
    llvm::Type* vTyRaw = (ctx.isRefcountModel(vName) || ctx.isMemV3ContainerHandle(vName))
        ? i8p
        : static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(vName)));
    if (kTy == nullptr) { kTy = i32Ty; }
    if (vTyRaw == nullptr) { vTyRaw = i32Ty; }
    llvm::DataLayout dl(ctx.module().getDataLayout());

    int32_t keyKind{}; int64_t keyStride{}; int32_t valKind{}; int64_t valStride{};
    llvm::GlobalVariable* valNodes = nullptr; int32_t valNodesCount = 0;
    classifyMapKV(kName, vName, kTy, vTyRaw, keyKind, keyStride, valKind, valStride, valNodes, valNodesCount);

    // Pointer slot. A memV3 container GLOBAL reuses its existing pointer-typed global var (§5).
    IRType* const ptrTy = ctx.ir_gen->getPointerTy();
    auto gsymIt = ctx.symbol_table.find(decl->varName);
    const bool isGlobalDecl = (gsymIt != ctx.symbol_table.end() && gsymIt->second.is_global);
    IRValue* alloca = nullptr;
    llvm::Value* slot = nullptr;
    if (isGlobalDecl) {
        alloca = gsymIt->second.ir_alloca_inst;
        slot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
    } else {
        alloca = ctx.ir_gen->createAlloca(ptrTy, decl->varName);
        slot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), slot));
    }

    Expr* const iv = decl->initialValue.get();
    // A plain local (`a`) → resolveVariable + incref. A MEMBER access (`obj.field`) or an at-element
    // (`{at:[outer,i]}`, spec/61 §5.7 nested map) is a map FIELD/element handle → share via
    // visitExpression + incref (isShareMember). resolveVariable fails on a dotted name → null map →
    // crash on use (df8).
    bool isShareVar = false;
    bool isShareMember = false;
    if (iv != nullptr) {
        if (auto* const ve = dynamic_cast<VariableExpr*>(iv); ve != nullptr) {
            if (ve->name.find('.') != std::string::npos || ve->name.find('<') != std::string::npos) {
                isShareMember = true;
            }
            else { isShareVar = true; }
        } else if ((dynamic_cast<AtExpr*>(iv)) != nullptr) {
            isShareMember = true;
        } else {
            // no other case
        }
    }
    bool isCopy = false;
    bool isClone = false;
    if (iv != nullptr) { if (auto* const ce = dynamic_cast<CallExpr*>(iv); ce != nullptr) {
        if (ce->functionName == "sys.copy")  { isCopy  = true; }
        if (ce->functionName == "sys.clone") { isClone = true; }
    } }
    if (!isCopy && !isClone && isContainerAccessorCall(ctx, iv, decl->typeName)) { isShareMember = true; }

    llvm::Value* handle = nullptr;
    if (isShareVar) {
        auto* const ve = static_cast<VariableExpr*>(iv);
        Symbol* const src = resolveVariable(ve->name);
        if (src != nullptr) {
            llvm::Value* const srcSlot = (src->ir_alloca_inst != nullptr)
                ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(src->ir_alloca_inst)) : src->alloca_inst;
            handle = ctx.builder.CreateLoad(i8p, srcSlot, "maph_src");
            llvm::Function* const inc = ctx.getFunction("aiml_map_handle_incref", ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(inc, { handle }));
        }
    } else if (isShareMember) {
        // spec/61 §5.7: member/at map handle → share (incref). visitExpression yields the field/element
        // handle pointer (resolveProperty / at nested-map branch).
        IRValue* const v = visitExpression(iv);
        handle = v != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v)) : nullptr;
        if (handle != nullptr) {
            llvm::Function* const inc = ctx.getFunction("aiml_map_handle_incref", ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(inc, { handle }));
        }
    } else if (isClone) {
        // spec/61 §5.1 (F1): deep clone via the memoized descriptor walker (model/ptr values cloned
        // once each). The walker reads the source handle from srcSlot and writes a fresh handle into
        // `slot`. Required for move-only value types so the two maps never double-free a value.
        auto* const ce = static_cast<CallExpr*>(iv);
        llvm::Value* tmpSlot = nullptr; bool tmpOwned = false;
        llvm::Value* const srcSlot = ce->args.empty() ? nullptr : containerCopySource(ce->args[0].get(), decl, tmpSlot, tmpOwned);
        if (srcSlot != nullptr) { emitContainerCloneDeep(slot, srcSlot, decl->typeName); }
        releaseContainerCopyTemp(tmpSlot, tmpOwned, decl->typeName);
        handle = nullptr;   // emitContainerCloneDeep wrote `slot` directly
    } else if (isCopy) {
        if (vName.rfind("ptr<", 0) == 0) {
            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "shallow copy of map<...:" + vName +
                ">: the value type is move-only (a unique owner) — {copy} would duplicate one "
                "owner into two maps (double free). Use {clone} (deep) instead (§10/§5.1).");
        }
        auto* const ce = static_cast<CallExpr*>(iv);
        llvm::Value* tmpSlot = nullptr; bool tmpOwned = false;
        llvm::Value* const srcSlot = ce->args.empty() ? nullptr : containerCopySource(ce->args[0].get(), decl, tmpSlot, tmpOwned);
        llvm::Value* const srcHandle = srcSlot != nullptr ? ctx.builder.CreateLoad(i8p, srcSlot, "maph_copysrc") : nullptr;
        llvm::Function* const cp = ctx.getFunction("aiml_map_handle_copy", i8p, {i8p, i64Ty, i64Ty, i32Ty, i32Ty});
        handle = ctx.builder.CreateCall(cp, { srcHandle != nullptr ? srcHandle
                                              : llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)),
                                              ctx.builder.getInt64(keyStride), ctx.builder.getInt64(valStride),
                                              ctx.builder.getInt32(keyKind), ctx.builder.getInt32(valKind) }, "maph_copy");
        releaseContainerCopyTemp(tmpSlot, tmpOwned, decl->typeName);
    } else if (iv != nullptr && (dynamic_cast<CallExpr*>(iv)) != nullptr) {
        // spec/61 §5 (memV3): init from a call that RETURNS a map → the callee handed us a handle
        // (moved). Use it directly; no fresh alloc, no incref (we own the returned rc).
        IRValue* const cv = visitExpression(iv);
        handle = cv != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(cv)) : nullptr;
    } else {
        llvm::Function* const nw = ctx.getFunction("aiml_map_handle_new", i8p, {});
        handle = ctx.builder.CreateCall(nw, {}, "maph_new");
        // spec/61 §5 (memV3): a map LITERAL initializer `{ k: v, ... }` is a DictLiteralExpr. The
        // handle path previously fell through to a fresh EMPTY map and DROPPED the entries → the map
        // was empty at runtime (deck_limit_tbl.contains → 0; legacy/OFF populated it, memV3 did not).
        // Populate the fresh handle with one put per entry, mirroring the inline path (line ~1594).
        auto* const dictLit = dynamic_cast<DictLiteralExpr*>(iv);
        int32_t initCap = 4;
        if (dictLit != nullptr && static_cast<int>(dictLit->entriesExpr.size()) > initCap) { initCap = static_cast<int>(dictLit->entriesExpr.size()); }
        MapImpl::initMap(ctx, handle, kTy, vTyRaw, initCap);
        if (dictLit != nullptr && !dictLit->entriesExpr.empty()) {
            auto* const mapStructTy = MapImpl::getMapStructType(ctx, kTy, vTyRaw);
            for (auto& [keyStr, valExpr] : dictLit->entriesExpr) {
                llvm::Value* kVal = nullptr;
                if (kName == "string") {
                    kVal = ctx.builder.CreateGlobalString(keyStr, "mlit_k");
                } else if (kName == "i32") {
                    kVal = ctx.builder.getInt32(static_cast<int32_t>(std::stoll(keyStr)));
                } else if (kName == "i64") {
                    kVal = ctx.builder.getInt64(std::stoll(keyStr));
                } else if (ctx.enums.count(kName) != 0 || ctx.enums.count(ctx.qualify(kName)) != 0) {
                    const auto& enumVals = (ctx.enums.count(kName) != 0)
                        ? ctx.enums[kName] : ctx.enums[ctx.qualify(kName)];
                    auto it = enumVals.find(keyStr);
                    if (it == enumVals.end()) {
                        LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "map literal: enum '" + kName +
                                  "' has no value named '" + keyStr + "'");
                        continue;
                    }
                    kVal = ctx.builder.getInt32(static_cast<int32_t>(it->second));
                } else {
                    LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "map literal: key type '" + kName +
                              "' not supported yet");
                    continue;
                }
                IRValue* const vv = visitExpression(valExpr.get());
                if (vv == nullptr) { continue; }
                llvm::Value* v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(vv));
                if (vTyRaw->isIntegerTy() && v->getType()->isIntegerTy() && v->getType() != vTyRaw) {
                    v = ctx.builder.CreateZExtOrTrunc(v, vTyRaw, "mlit_v");
                } else if (vTyRaw->isFloatingPointTy() && v->getType()->isFloatingPointTy() && v->getType() != vTyRaw) {
                    v = ctx.builder.CreateFPCast(v, vTyRaw, "mlit_v");
                } else {
                    // No other case.
                }
                MapImpl::put(ctx, handle, kVal, v, mapStructTy, vName == "string");
            }
        }
    }
    if (handle != nullptr) { static_cast<void>(ctx.builder.CreateStore(handle, slot)); }

    Symbol sym;
    sym.ir_alloca_inst  = alloca;
    sym.ir_type         = ptrTy;
    sym.ir_element_type = ctx.ir_gen->wrapType(MapImpl::getMapStructType(ctx, kTy, vTyRaw));
    sym.typeName        = decl->typeName;
    sym.is_const        = decl->is_const;
    sym.is_volatile     = decl->is_volatile;
    sym.lifetime        = decl->lifetime;
    sym.is_byref_arg    = true;
    sym.is_global       = isGlobalDecl;   // preserve global storage class (slot IS the global var)
    const OwnershipId declOid = (ctx.ownershipPlan != nullptr && ctx.ownershipPlan->declarations.count(decl) != 0)
        ? ctx.ownershipPlan->declarations.at(decl) : NoOwnership;
    sym.ownershipId     = declOid;
    ctx.symbol_table[decl->varName] = sym;

    if (!isGlobalDecl && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled && !ctx.cleanupStack.empty()) {
        CompilerContext::ScopeDrop sd;
        sd.addr = slot;
        sd.kind = 3;
        sd.isListHandle = true;   // reused flag: kind 3 + isListHandle → aiml_map_handle_release
        sd.keyKind = keyKind;
        sd.keyStride = keyStride;
        sd.elemKind = valKind;    // kind 3 uses elemKind as the VALUE kind
        sd.elemSize = valStride;  // kind 3 uses elemSize as the VALUE stride
        sd.serNodes = valNodes;
        sd.serNodesCount = valNodesCount;
        if (ctx.memV3 && ctx.isMemV3ContainerHandle(vName)) {
            // spec/61 §5.7 outer drop: decref each nested container value via its handle-rooted descriptor.
            int32_t nc = 0;
            if (llvm::GlobalVariable* const hd = elemHandleSerNodes(vName, nc); hd != nullptr) {
                sd.elemKind = 2; sd.elemSize = valStride; sd.serNodes = hd; sd.serNodesCount = nc;
            }
        }
        sd.ownershipId = declOid;
        sd.debugName = decl->varName; sd.debugType = decl->typeName;
        ctx.cleanupStack.back().push_back(sd);
    }
}

// spec/61 §5 Option B (memV3): a buffer value-local becomes a refcounted HANDLE, mirroring the
// list/map handle path. Fresh init → aiml_buffer_handle_new (data alloc'd on demand by .alloc);
// init from another buffer var → SHARE (incref); { copy } → independent buffer; scope-exit
// decref (kind 8) frees data + block at rc 0. No element ownership (raw bytes).
void Compiler::emitBufferHandleDecl(DeclStmt* decl) {
    auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();

    IRType* const ptrTy = ctx.ir_gen->getPointerTy();
    auto gsymIt = ctx.symbol_table.find(decl->varName);
    const bool isGlobalDecl = (gsymIt != ctx.symbol_table.end() && gsymIt->second.is_global);
    IRValue* alloca = nullptr;
    llvm::Value* slot = nullptr;
    if (isGlobalDecl) {
        alloca = gsymIt->second.ir_alloca_inst;   // memV3 container global reuses its global var (§5)
        slot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
    } else {
        alloca = ctx.ir_gen->createAlloca(ptrTy, decl->varName);
        slot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), slot));
    }

    Expr* const iv = decl->initialValue.get();
    // Plain local → resolveVariable + incref. Member (`obj.field`) / at-element → share via
    // visitExpression + incref (dotted name would give null via resolveVariable → crash; §5.7).
    bool isShareVar = false;
    bool isShareMember = false;
    if (iv != nullptr) {
        if (auto* const ve = dynamic_cast<VariableExpr*>(iv); ve != nullptr) {
            if (ve->name.find('.') != std::string::npos || ve->name.find('<') != std::string::npos) {
                isShareMember = true;
            }
            else { isShareVar = true; }
        } else if ((dynamic_cast<AtExpr*>(iv)) != nullptr) {
            isShareMember = true;
        } else {
            // no other case
        }
    }
    bool isCopyClone = false;
    if (iv != nullptr) { if (auto* const ce = dynamic_cast<CallExpr*>(iv); ce != nullptr) {
        isCopyClone = (ce->functionName == "sys.copy" || ce->functionName == "sys.clone");
    } }
    if (!isCopyClone && isContainerAccessorCall(ctx, iv, decl->typeName)) { isShareMember = true; }

    llvm::Value* handle = nullptr;
    if (isShareVar) {
        auto* const ve = static_cast<VariableExpr*>(iv);
        Symbol* const src = resolveVariable(ve->name);
        if (src != nullptr) {
            llvm::Value* const srcSlot = (src->ir_alloca_inst != nullptr)
                ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(src->ir_alloca_inst)) : src->alloca_inst;
            handle = ctx.builder.CreateLoad(i8p, srcSlot, "bufh_src");
            llvm::Function* const inc = ctx.getFunction("aiml_buffer_handle_incref", ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(inc, { handle }));
        }
    } else if (isShareMember) {
        IRValue* const v = visitExpression(iv);
        handle = v != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v)) : nullptr;
        if (handle != nullptr) {
            llvm::Function* const inc = ctx.getFunction("aiml_buffer_handle_incref", ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(inc, { handle }));
        }
    } else if (isCopyClone) {
        auto* const ce = static_cast<CallExpr*>(iv);
        llvm::Value* tmpSlot = nullptr; bool tmpOwned = false;
        llvm::Value* const srcSlot = ce->args.empty() ? nullptr : containerCopySource(ce->args[0].get(), decl, tmpSlot, tmpOwned);
        llvm::Value* const srcHandle = srcSlot != nullptr ? ctx.builder.CreateLoad(i8p, srcSlot, "bufh_copysrc") : nullptr;
        llvm::Function* const cp = ctx.getFunction("aiml_buffer_handle_copy", i8p, {i8p});
        handle = ctx.builder.CreateCall(cp, { srcHandle != nullptr ? srcHandle
                                              : llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)) }, "bufh_copy");
        releaseContainerCopyTemp(tmpSlot, tmpOwned, decl->typeName);
    } else if (auto* const bufLit = dynamic_cast<BufferLiteralExpr*>(iv); bufLit != nullptr) {
        // [v1, v2, ...] → fresh handle, one write per element (spec/11, spec/44_3 §3.1).
        llvm::Function* const nw = ctx.getFunction("aiml_buffer_handle_new", i8p, {});
        handle = ctx.builder.CreateCall(nw, {}, "bufh_lit");
        BufferImpl::alloc(ctx, handle, ctx.builder.getInt32(4096));
        std::string elemName = decl->typeName.substr(7, decl->typeName.size() - 8);
        llvm::Type* const elemTy = ctx.getLLVMType(elemName);
        for (auto& elem : bufLit->elements) {
            IRValue* const ev = visitExpression(elem.get());
            if (ev == nullptr) { continue; }
            llvm::Value* v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(ev));
            if (elemTy != nullptr && v->getType() != elemTy) {
                if (elemTy->isFloatingPointTy() && v->getType()->isFloatingPointTy()) {
                    v = ctx.builder.CreateFPCast(v, elemTy, "fp_cast");
                }
                else if (elemTy->isIntegerTy() && v->getType()->isIntegerTy()) {
                    v = ctx.builder.CreateZExtOrTrunc(v, elemTy, "int_cast");
                } else {
                    // no other case
                }
            }
            BufferImpl::write(ctx, handle, v, elemTy != nullptr ? elemTy : v->getType());
        }
    } else if (iv != nullptr && (dynamic_cast<CallExpr*>(iv)) != nullptr) {
        // spec/61 §5 (memV3): init from a call that RETURNS a buffer → use the returned handle.
        IRValue* const cv = visitExpression(iv);
        handle = cv != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(cv)) : nullptr;
    } else {
        llvm::Function* const nw = ctx.getFunction("aiml_buffer_handle_new", i8p, {});
        handle = ctx.builder.CreateCall(nw, {}, "bufh_new");
    }
    if (handle != nullptr) { static_cast<void>(ctx.builder.CreateStore(handle, slot)); }

    Symbol sym;
    sym.ir_alloca_inst  = alloca;
    sym.ir_type         = ptrTy;
    sym.ir_element_type = ctx.ir_gen->wrapType(ctx.getLLVMType("buffer"));
    sym.typeName        = decl->typeName;
    sym.is_const        = decl->is_const;
    sym.is_volatile     = decl->is_volatile;
    sym.lifetime        = decl->lifetime;
    sym.is_byref_arg    = true;
    sym.is_global       = isGlobalDecl;   // preserve global storage class (slot IS the global var)
    const OwnershipId declOid = (ctx.ownershipPlan != nullptr && ctx.ownershipPlan->declarations.count(decl) != 0)
        ? ctx.ownershipPlan->declarations.at(decl) : NoOwnership;
    sym.ownershipId     = declOid;
    ctx.symbol_table[decl->varName] = sym;

    if (!isGlobalDecl && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled && !ctx.cleanupStack.empty()) {
        CompilerContext::ScopeDrop sd;
        sd.addr = slot;
        sd.kind = 8;   // buffer handle → aiml_buffer_handle_release
        sd.isListHandle = true;   // memV3 refcounted handle → always-emit on the return path (§5)
        sd.ownershipId = declOid;
        sd.debugName = decl->varName; sd.debugType = decl->typeName;
        ctx.cleanupStack.back().push_back(sd);
    }
}

// spec/61 §5.4/§7: a value Model is MOVE-ONLY when it (transitively) owns a unique resource that a
// member-wise value-copy would duplicate → double-free / dangling. Such a model cannot be value-copied
// (bind ref<Model> to borrow, or { clone } for an independent copy). The move-only-inducing fields are
// an owning ptr<T> (a unique box) and a `tensor` (Class-4 resource, single-owner via owns_data). A
// shared<T> field is co-ownable (incref, NOT move-only); a ref<T> field is a non-owning borrow (NOT
// move-only). Nested value-model fields are checked transitively (cycle-guarded).
static bool modelIsMoveOnly(CompilerContext& ctx, const std::string& className,
                            std::set<std::string>& seen) {
    if (!seen.insert(className).second) { return false; }   // cycle guard (value nesting is acyclic anyway)
    auto it = ctx.classes.find(className);
    if (it == ctx.classes.end() || it->second.isBuiltin || it->second.type == nullptr) { return false; }
    for (auto& mkv : it->second.members) {
        const std::string& t = mkv.second.typeName;
        if (t.rfind("ptr<", 0) == 0) { return true; }       // unique owning box
        if (t == "tensor" || t == "thread_handle" || t == "gl_texture" || t == "gl_cubemap" || t == "gl_timer_query" || t == "gl_buffer" || t == "gl_vao" || t == "process") { return true; }   // Class-4 unique resource
        // A bare nested value-model field: recurse (a ptr<>/ref<>/shared<> wrapper is not a value
        // nesting — ptr is caught above, ref/shared are borrow/co-own, neither makes the parent
        // move-only through a value copy of this slot).
        const bool nestedModel = ctx.classes.count(t) != 0 && !ctx.classes[t].isBuiltin;
        if (nestedModel ? modelIsMoveOnly(ctx, t, seen) : false) {
            return true;
        }
    }
    return false;
}
static bool modelIsMoveOnly(CompilerContext& ctx, const std::string& className) {
    std::set<std::string> seen;
    return modelIsMoveOnly(ctx, className, seen);
}
bool aimlModelIsMoveOnly(CompilerContext& ctx, const std::string& className) {
    return modelIsMoveOnly(ctx, className);
}

void Compiler::visitDeclStmt(DeclStmt* decl) {
    // spec/03a `let`: the parser left the type empty for us to infer from the initializer.
    // Reject a bare container initializer first (it would silently alias — §4), then infer;
    // an undecidable type points the user back at `decl`. Done before the checks below so
    // they all see the resolved type.
    if (decl->is_let && decl->typeName.empty()) {
        if (auto* const ve = dynamic_cast<VariableExpr*>(decl->initialValue.get()); ve != nullptr) {
            const std::string vt = declaredTypeOfExpr(ve);
            if (ctx.isMemV3ContainerHandle(vt) || vt.rfind("list<", 0) == 0
                || vt.rfind("map<", 0) == 0 || vt.rfind("cascade<", 0) == 0) {
                LOG_ERROR(ctx.fmtLoc(decl->sourceNode, decl->sourceLine, decl->sourceColumn) +
                    "`let " + decl->varName + "` would alias the container '" + ve->name +
                    "' (a shared handle — a write through either is seen by both). Write "
                    "`{ copy: " + ve->name + " }` for an independent one, use '" + ve->name +
                    "' directly, or `decl` to alias on purpose (spec/03a §4).");
                return;
            }
        }
        const std::string inferred = inferLetType(decl->initialValue.get());
        if (inferred.empty()) {
            LOG_ERROR(ctx.fmtLoc(decl->sourceNode, decl->sourceLine, decl->sourceColumn) +
                "cannot infer a type for let binding '" + decl->varName + "' from its initializer — "
                "use decl: [" + decl->varName + ", type, value] (spec/03a §3).");
            return;
        }
        decl->typeName = inferred;
    }
    if (ctx.isRefContainerType(decl->typeName))
        LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + ctx.refContainerError("variable '" + decl->varName + "'", decl->typeName));
    if (!ctx.anyElementContainer(decl->typeName).empty())
        LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + ctx.anyElementError("variable '" + decl->varName + "'", decl->typeName));
    static_cast<void>(ctx.validateIdentifier(decl->varName, "variable", decl->sourceNode,
                           decl->sourceLine, decl->sourceColumn));

    IRType* const ty = ctx.ir_gen->resolveType(decl->typeName);
    if (ty == nullptr) { return; }

    // spec/61 §5.4/§7: binding a VALUE `Model` to an `at`/`get` read MATERIALISES a value-copy
    // (member-wise, incref fields). That is forbidden when the model is MOVE-ONLY — it has a
    // `ptr<T>` field (a unique owner): copying would duplicate the one box into two owners
    // (double-free). `at`/`get` on such an element yields a `ref<T>` borrow, so the only legal
    // bindings are `ref<Model>` (borrow) or `{ clone: … }` (a fresh box). Reject the value-copy
    // form here (memV3; the accessor read never destructively moves out of a container).
    if (ctx.memV3 && decl->initialValue) {
        const std::string& dtn = decl->typeName;
        if (modelIsMoveOnly(ctx, dtn)) {
            Expr* const iv0 = decl->initialValue.get();
            std::string acc;
            if ((dynamic_cast<AtExpr*>(iv0)) != nullptr) { acc = "at"; }
            else if (auto* const ce = dynamic_cast<CallExpr*>(iv0); ce != nullptr) {
                const std::string& fn = ce->functionName; const size_t dp = fn.rfind('.');
                std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                if (sn == "at" || sn == "get" || sn == "first" || sn == "last" || sn == "get_copy") { acc = sn; }
            } else {
                // No other case.
            }
            if (!acc.empty()) {
                LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "decl: '" + decl->varName + "' binds a VALUE '"
                    + dtn + "' to a '" + acc + "' read, which value-copies a MOVE-ONLY model (it owns a "
                    "ptr<T>/tensor resource, §7) — duplicating a unique owner (double-free / dangling). "
                    "Bind 'ref<" + dtn + ">' to borrow it, or use '{ clone: … }' for an independent copy "
                    "(§5.4/§7).");
                return;
            }
        }
    }

    // spec/61 §5.4: `.get`/`.at`/`.first`/`.last` on a container (list/map/cascade) or a Class-6 store
    // (Kv/Store/TimeSeries/VecStore) yields a `ref<T>` BORROW — it never hands out a second owner. So
    // binding the read to a `ptr<T>` (a UNIQUE OWNER) is illegal: the borrow would be treated as owned
    // and freed on drop/reassign (the test_model / db-reopen double-free class). Bind `ref<T>` to
    // borrow, or use `get_copy` for an independent owned copy (which already exists — §5.4). Scoped to
    // KNOWN borrow-returning receivers so a user method happening to be named `get` is not caught.
    const bool ptrBind = ctx.memV3 && decl->initialValue && decl->typeName.rfind("ptr<", 0) == 0;
    if (ptrBind ? rejectPtrBindOfBorrow(decl->initialValue.get(), decl->varName, decl->typeName, decl->sourceNode) : false) {
        return;
    }

    // ── spec/61 §5 Option B (memV3): list<T>/cascade<X> value-LOCAL = refcounted HANDLE ──────────
    // The slot holds a POINTER to a heap block [i32 rc][i32 pad][{size,cap,data}]; the stored
    // pointer targets the {size,cap,data} part so every ListImpl op is unchanged, reached via the
    // is_byref_arg deref. Assignment shares (incref → aliasing); scope-exit decrefs (frees data +
    // block at rc 0). LOCALS only here (globals/model fields stay inline — Stage B). The whole
    // block is gated on ctx.memV3, so the OFF/deployed path is byte-identical.
    {
        const bool isListLocal = (decl->typeName.rfind("list<", 0) == 0 && decl->typeName.back() == '>');
        const bool isCascadeLocal = (decl->typeName.rfind("cascade<", 0) == 0 && decl->typeName.back() == '>');
        // Two entry conditions into the handle-decl path:
        //  • LOCAL: not yet in symbol_table + inside a cleanup scope (the normal case).
        //  • GLOBAL WITH INITIALIZER (§5 storage-location invariance): a container global is a handle
        //    now, so its share/adopt/copy initializer must run the handle path (writing the existing
        //    global var), not the OFF inline fall-through. A global WITHOUT an initializer is prepared
        //    by the Phase-2 prologue instead (handle_new), so it is NOT taken here.
        auto gsIt = ctx.symbol_table.find(decl->varName);
        const bool declGlobalInit = ctx.memV3 && !decl->is_extern && decl->initialValue
            && gsIt != ctx.symbol_table.end() && gsIt->second.is_global
            && ctx.isMemV3ContainerHandle(decl->typeName);
        const bool declLocal = ctx.symbol_table.count(decl->varName) == 0 && !ctx.cleanupStack.empty();
        if (ctx.memV3 && (isListLocal || isCascadeLocal) && !decl->is_extern
            && (declLocal || declGlobalInit)) {
            emitListHandleDecl(decl, isCascadeLocal);
            return;
        }
        const bool isMapLocal = (decl->typeName.rfind("map<", 0) == 0 && decl->typeName.back() == '>');
        if (ctx.memV3 && isMapLocal && !decl->is_extern
            && (declLocal || declGlobalInit)) {
            emitMapHandleDecl(decl);
            return;
        }
        const bool isBufLocal = (decl->typeName == "buffer"
            || (decl->typeName.rfind("buffer<", 0) == 0 && decl->typeName.back() == '>'));
        if (ctx.memV3 && isBufLocal && !decl->is_extern
            && (declLocal || declGlobalInit)) {
            emitBufferHandleDecl(decl);
            return;
        }
    }

    // spec/61 §6.2/§10: illegal cross-kind assignments (localized, no flow analysis; memV3-gated →
    // OFF path unchanged). The §6.2 matrix forbids:
    //   • ptr<T>    ← shared<T>  (cannot extract unique ownership from a co-owned object), and
    //   • ptr<T>    ← ref<T>     (a borrow does not own), and
    //   • shared<T> ← ref<T>     (a borrow cannot become a co-owner).
    if (ctx.memV3 && decl->initialValue) {
        const bool tgtPtr    = decl->typeName.rfind("ptr<", 0) == 0;
        const bool tgtShared = decl->typeName.rfind("shared<", 0) == 0;
        if (tgtPtr || tgtShared) {
            if (auto* const sv = dynamic_cast<VariableExpr*>(decl->initialValue.get()); sv != nullptr) {
                Symbol* const ss = resolveVariable(sv->name);
                const std::string sty = ss != nullptr ? ss->typeName : std::string();
                if (tgtPtr && sty.rfind("shared<", 0) == 0)
                    LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "illegal shared<T> → ptr<T> assignment ('"
                        + decl->varName + "' <- '" + sv->name + "'): a unique owner cannot be extracted "
                        "from a shared (co-owned) object (§6.2/§10). Borrow it as ref<T>, or co-own as shared<T>.");
                else if (tgtPtr && sty.rfind("ref<", 0) == 0)
                    LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "illegal ref<T> → ptr<T> assignment ('"
                        + decl->varName + "' <- '" + sv->name + "'): a borrow does not own, so it cannot "
                        "become a unique owner (§6.2/§10).");
                else if (tgtShared && sty.rfind("ref<", 0) == 0)
                    LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "illegal ref<T> → shared<T> assignment ('"
                        + decl->varName + "' <- '" + sv->name + "'): a borrow does not own, so it cannot "
                        "become a co-owner (§6.2/§10).");
                else { /* no other case */ }
            }
        }
    }

    // ── AIML v2 (doc/aiml_v2_impl_plan.md P1/P5): refcounted MODEL local ─────────────────────────
    // A heap-field model is a shared refcounted heap object. The local's alloca holds a %M*
    // (pointer), NOT an inline struct — exactly like a ptr<M> box, so the existing pointer-element
    // auto-deref (resolveProperty / resolvePropertyWritePtr: `baseElemTy->isPointer()`) gives field
    // read/write for free. Entirely isolated from the v1 path below; only reachable when
    // AIML_MODEL_REFCOUNT is ON (isRefcountModel gates it). OFF stays byte-for-byte v1.
    if (ctx.isRefcountModel(decl->typeName)) {
        if (ctx.symbol_table.count(decl->varName) != 0) {
            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "Variable shadowing is not allowed: '"
                      + decl->varName + "' is already declared in an outer scope");
            return;
        }
        auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        IRType* const ptrTy = ctx.ir_gen->getPointerTy();
        IRValue* const palloca = ctx.ir_gen->createAlloca(ptrTy, decl->varName);
        llvm::Value* const pallocaRaw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(palloca));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), pallocaRaw));

        // ctx.classes is keyed by the BARE class name. Under memV3 the decl type is `shared<T>`
        // (wrapped), so look up T — otherwise `ci` is end() and the size/field-init/scope-drop all
        // silently fall away (leak, or a deref of end() for a no-init decl). Under v2 the refcount
        // decl type is already the bare name, so the strip is a no-op → byte-identical.
        std::string bareModelClass = decl->typeName;
        if (ctx.memV3 && bareModelClass.rfind("shared<", 0) == 0 && bareModelClass.back() == '>') {
            bareModelClass = bareModelClass.substr(7, bareModelClass.size() - 8);
        }
        auto ci = ctx.classes.find(bareModelClass);

        // Produce the object pointer to store into the slot.
        llvm::Value* objPtr = nullptr;
        bool shareIncref = false;   // true → the init is a borrow/share of an existing object
        if (!decl->initialValue) {
            // No initializer: allocate a fresh, default-initialised model (refcount 1).
            const uint64_t allocSize = (ci != ctx.classes.end() && ci->second.padded_size > 0)
                ? static_cast<uint64_t>(ci->second.padded_size)
                : ctx.module().getDataLayout().getTypeAllocSize(ci->second.type);
            llvm::Function* const allocFn = ctx.getFunction("aiml_model_alloc", i8p, { ctx.getSizeType() });
            objPtr = ctx.builder.CreateCall(allocFn, { ctx.getSizeConst(allocSize) }, "refmodel_alloc");
            initClassContainerMembers(objPtr, bareModelClass);
        } else {
            // Evaluate the initializer → a %M* (NewExpr / producer call → owned move; a
            // VariableExpr / AtExpr / member-access → a shared borrow → incref).
            Expr* const iv = decl->initialValue.get();
            // spec/61 §6.2 adopt (`{ share: p }`, lowered to the bare source before here): a
            // ptr<T> SOURCE is turned into a co-owned shared<T> block (realloc [rc=1|fields], move
            // the fields, free the old block, source moved-out). A shared<T> source co-owns (incref);
            // a plain value source is not an adopt. Detect it from the source variable's type.
            // memV3-only: under the legacy v2 `modelRefcount` flag a `ptr<T>` is itself a MODL, so
            // the realloc-and-raw-free adopt would be wrong there — keep v2 byte-identical.
            bool adoptFromPtr = false;
            if (ctx.memV3) { if (auto* const ve = dynamic_cast<VariableExpr*>(iv); ve != nullptr) {
                Symbol* const ssym = resolveVariable(ve->name);
                if (ssym != nullptr && ssym->typeName.rfind("ptr<", 0) == 0) { adoptFromPtr = true; }
            } }
            if ((dynamic_cast<AtExpr*>(iv)) != nullptr) { shareIncref = true; }
            else if (auto* const ve = dynamic_cast<VariableExpr*>(iv); ve != nullptr) { (void)ve; shareIncref = !adoptFromPtr; }
            else if (auto* const ce = dynamic_cast<CallExpr*>(iv); ce != nullptr) {
                const std::string& fn = ce->functionName;
                const size_t dp = fn.rfind('.');
                std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                // A producer (owns_return) call MOVES its fresh ref; a plain accessor
                // (at/get/first/last that is NOT owns_return) SHARES → incref.
                if ((sn == "at" || sn == "get" || sn == "first" || sn == "last")
                    && !ctx.ownsReturnMatches(sn, decl->typeName)) {
                    shareIncref = true;
                }
            } else {
                // No other case.
            }
            // spec/61 §6.2: a `{ new: T }` initialising a shared<T> local must allocate a REFCOUNTED
            // [rc=1|fields] block. visitNewExpr keys that off deserializeTargetType (the decl's
            // shared<> type); this branch previously never set it, so `new` fell to the header-less
            // calloc path and a later incref/decref read the rc header out of bounds (valgrind OOB,
            // rc silently a no-op → leak). Set it around the init eval, restore after.
            std::string savedDTT = ctx.deserializeTargetType;
            if (ctx.memV3) { ctx.deserializeTargetType = decl->typeName; }
            IRValue* const initV = visitExpression(iv);
            if (ctx.memV3) { ctx.deserializeTargetType = savedDTT; }
            objPtr = initV != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initV)) : nullptr;
            if (objPtr != nullptr && adoptFromPtr) {
                // ptr<T> → shared<T>: realloc into [rc=1|fields], move fields, free old block raw.
                // Size from the BARE class T (`ci` above already resolved it).
                const uint64_t allocSize = (ci != ctx.classes.end() && ci->second.padded_size > 0)
                    ? static_cast<uint64_t>(ci->second.padded_size)
                    : (ci != ctx.classes.end() && ci->second.type != nullptr
                        ? ctx.module().getDataLayout().getTypeAllocSize(ci->second.type) : 0);
                llvm::Function* const adoptFn = ctx.getFunction("aiml_model_adopt", i8p, { i8p, ctx.getSizeType() });
                objPtr = ctx.builder.CreateCall(adoptFn, { objPtr, ctx.getSizeConst(allocSize) }, "model_adopt");
                // The source ptr<T> is moved-out: null its slot + drop its scope-cleanup so the
                // old (now-freed) block is not freed again.
                consumeLocalDrop(iv);
            }
            if (objPtr != nullptr && ctx.kvGetCalled && ci != ctx.classes.end() && ci->second.serNodesVar != nullptr) {
                // AIML v2 P6b: kv.get/get_copy returns a pointer into the runtime's DECODE CACHE
                // (a plain struct buffer the runtime owns — NOT a MODL). Deep-copy it into a fresh
                // refcounted MODL shell so this local owns a decref-safe, independent reference.
                const uint64_t allocSize = (ci->second.padded_size > 0)
                    ? static_cast<uint64_t>(ci->second.padded_size)
                    : ctx.module().getDataLayout().getTypeAllocSize(ci->second.type);
                llvm::Function* const allocFn = ctx.getFunction("aiml_model_alloc", i8p, { ctx.getSizeType() });
                llvm::Value* const newObj = ctx.builder.CreateCall(allocFn, { ctx.getSizeConst(allocSize) }, "kv_model_alloc");
                llvm::Type* const ptrT = llvm::PointerType::get(ctx.context, 0);
                llvm::Function* const dcp = ctx.getFunction("aiml_ser_deep_copy",
                    ctx.builder.getVoidTy(), {ptrT, ptrT, ptrT, ctx.builder.getInt32Ty()});
                static_cast<void>(ctx.builder.CreateCall(dcp, { newObj, objPtr,
                    static_cast<llvm::Value*>(ci->second.serNodesVar),
                    ctx.builder.getInt32(ci->second.serNodesCount) }));
                objPtr = newObj;
                shareIncref = false;   // owned fresh MODL — no incref (move)
                ctx.kvGetCalled = false; ctx.kvGetCopy = false;
            } else if (objPtr != nullptr && shareIncref) {
                llvm::Function* const inc = ctx.getFunction("aiml_model_incref", ctx.builder.getVoidTy(), {i8p});
                static_cast<void>(ctx.builder.CreateCall(inc, { objPtr }));
            } else {
                // No other case.
            }
        }
        if (objPtr != nullptr) { static_cast<void>(ctx.builder.CreateStore(objPtr, pallocaRaw)); }

        const OwnershipId declOid = (ctx.ownershipPlan != nullptr && ctx.ownershipPlan->declarations.count(decl) != 0)
            ? ctx.ownershipPlan->declarations.at(decl) : NoOwnership;
        Symbol sym;
        sym.ir_alloca_inst  = palloca;
        sym.ir_type         = ptrTy;
        sym.ir_element_type  = ptrTy;   // pointer element → field access auto-derefs (kept as-is per design)
        sym.typeName        = decl->typeName;
        sym.is_const        = decl->is_const;
        sym.lifetime        = decl->lifetime;
        sym.ownershipId     = declOid;
        ctx.symbol_table[decl->varName] = sym;

        // spec/61 §7 / v2 P5: scope-exit decref (kind 7). Frees the shell + inner heap at refcount 0.
        if (ctx.lifetimeDropsEnabled && decl->lifetime != "persistent"
            && !ctx.cleanupStack.empty() && ci != ctx.classes.end() && ci->second.serNodesVar != nullptr) {
            CompilerContext::ScopeDrop sd;
            sd.addr = pallocaRaw;
            sd.kind = 7;
            sd.serNodes = ci->second.serNodesVar;
            sd.serNodesCount = ci->second.serNodesCount;
            sd.ownershipId = declOid;
            sd.debugName = decl->varName; sd.debugType = decl->typeName;
            ctx.cleanupStack.back().push_back(sd);
        }
        return;
    }

    // Reset Kv.get/get_copy tracking flags at statement entry — they leak from
    // earlier statements (e.g. a `set: [x, kv.get(k)]` that doesn't consume them).
    // If this decl's initial value evaluation contains a kv.get/get_copy call,
    // the flags will be set fresh by visitObjectMethodCall before we check them below.
    ctx.kvGetCalled = false;
    ctx.kvGetCopy = false;
    ctx.kvGetValueType.clear();

    // Check if this variable was pre-promoted to a GlobalVariable (non-library
    // top-level path). If so, skip alloca creation and only emit the initializer.
    bool isPrePromotedGlobal = false;
    IRValue* alloca = nullptr;
    llvm::Value* unwrappedAlloca = nullptr;

    if (ctx.symbol_table.count(decl->varName) != 0) {
        auto& existing = ctx.symbol_table[decl->varName];
        if (existing.is_global && ctx.inTopLevelInit) {
            // Pre-promoted GlobalVariable — reuse storage, emit initializer in-order.
            isPrePromotedGlobal = true;
            alloca = existing.ir_alloca_inst;
            unwrappedAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
        } else {
            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "Variable shadowing is not allowed: '" + decl->varName
                      + "' is already declared in an outer scope");
            return;
        }
    }

    if (!isPrePromotedGlobal) {
        alloca = ctx.ir_gen->createAlloca(ty, decl->varName);
        // Zero-initialize the allocated memory
        unwrappedAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
    }

    llvm::Type* const unwrappedTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ty));
    if (!isPrePromotedGlobal) {
        static_cast<void>(ctx.builder.CreateStore(llvm::Constant::getNullValue(unwrappedTy), unwrappedAlloca));
    }
    
    std::string tName = decl->typeName;
    // Pre-promoted globals: container init was already emitted in the lib_init
    // prologue (Phase 2 of libraryMode in ast_compiler.cpp::compile).  Skip
    // here to avoid double-init (which would leak the first data buffer).
    if (isPrePromotedGlobal) {
        // fall through — initializer eval still happens below
    } else if (tName.find("list<") == 0 && tName.back() == '>') {
        // Auto-alloc the empty data buffer ONLY when there is no initializer (later populated
        // by push) OR the initializer is a buffer-literal (expands to element writes onto this
        // list). A call/variable initializer produces a FULL list struct that is memcpy'd over
        // this alloca below (the list<> init path) — pre-allocating a buffer here would orphan
        // it (a 32-byte leak per call; the DeckService/active_match_ids producer-list leak).
        const bool listLiteralInit = decl->initialValue &&
                               (dynamic_cast<BufferLiteralExpr*>(decl->initialValue.get())) != nullptr;
        if (!decl->initialValue || listLiteralInit) {
            std::string elemName = tName.substr(5, tName.length() - 6);
            // AIML v2 P3: a list<Model> stores %M* references (stride 8), so init with a pointer
            // element type. Otherwise the struct element type (v1 inline-value stride).
            llvm::Type* const elemTy = ctx.isRefcountModel(elemName)
                ? llvm::PointerType::get(ctx.context, 0)
                : static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(elemName)));
            if (elemTy != nullptr) { ListImpl::initList(ctx, unwrappedAlloca, elemTy, 4); }
        }
    } else if (tName.find("cascade<") == 0 && tName.back() == '>') {
        // cascade<X> shares the list<i32> layout; init the same way.
        llvm::Type* const elemTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType("i32")));
        if (elemTy != nullptr) { ListImpl::initList(ctx, unwrappedAlloca, elemTy, 4); }
    } else if (tName.find("map<") == 0 && tName.back() == '>') {
        std::string inner = tName.substr(4, tName.length() - 5);
        const size_t colon = inner.find(':');
        if (colon != std::string::npos) {
            std::string kName = inner.substr(0, colon);
            std::string vName = inner.substr(colon + 1);
            llvm::Type* const kTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(kName)));
            llvm::Type* const vTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(vName)));
            if (kTy != nullptr && vTy != nullptr) { MapImpl::initMap(ctx, unwrappedAlloca, kTy, vTy, 4); }
        }
    } else if (HashmapImpl::isHashmapType(tName)) {
        // spec/69: a fresh table unless initialised from another hashmap (shared, retained) or a
        // map literal (filled below by the literal's put calls on the fresh table).
        const bool isLiteral = decl->initialValue && (dynamic_cast<DictLiteralExpr*>(decl->initialValue.get())) != nullptr;
        if (!decl->initialValue || isLiteral) { HashmapImpl::initSlot(ctx, unwrappedAlloca, tName); }
    } else if (tName.find("chan<") == 0 && tName.back() == '>') {
        // Auto-init with capacity=0 (true rendezvous). Use chan.init(N) for buffered.
        if (!decl->initialValue) { ChanImpl::init(ctx, unwrappedAlloca, ctx.builder.getInt64(0)); }
    } else if (tName.rfind("buffer<", 0) == 0 && tName.back() == '>') {
        // Auto-alloc when there is no initializer OR when the initializer is a
        // buffer literal [v1, v2, ...] (which expands to push calls, not a struct copy).
        const bool isLiteral = decl->initialValue &&
                         (dynamic_cast<BufferLiteralExpr*>(decl->initialValue.get())) != nullptr;
        if (!decl->initialValue || isLiteral) {
            BufferImpl::alloc(ctx, unwrappedAlloca, ctx.builder.getInt32(4096));
        }
    } else if (tName == "ui_style" && !decl->initialValue) {
        // Initialize ui_style with current top-of-style-stack defaults
        auto* const p    = llvm::PointerType::get(ctx.context, 0);
        auto* const voidTy = ctx.builder.getVoidTy();
        static_cast<void>(ctx.builder.CreateCall(
            ctx.getFunction("aiml_ui_copy_current_style", voidTy, {p}),
            {unwrappedAlloca}));
    } else if (!decl->initialValue && ctx.classes.count(tName) != 0 &&
               !ctx.classes[tName].isBuiltin && ctx.classes[tName].type != nullptr) {
        // Local class-instance decl without initializer (no { new: ... }):
        // recursively initialise container-typed members so e.g. `.push` works
        // immediately on a freshly-decl'd list<T>/map<K:V> field.
        initClassContainerMembers(unwrappedAlloca, tName);
    } else {
        // No other case.
    }
    
    if (!isPrePromotedGlobal) {
        Symbol sym;
        sym.ir_alloca_inst = alloca;
        sym.ir_type = ctx.ir_gen->getPointerTy();
        sym.ir_element_type = ty;
        sym.typeName = decl->typeName;
        sym.is_const = decl->is_const;
        sym.is_volatile = decl->is_volatile;
        sym.lifetime = decl->lifetime;   // spec/61 ownership metadata (drop emission: later step)
        // spec/61 §4: the ownership-plan id for this declaration (gates its drop in visitBlockStmt).
        const OwnershipId declOid = (ctx.ownershipPlan != nullptr && ctx.ownershipPlan->declarations.count(decl) != 0)
            ? ctx.ownershipPlan->declarations.at(decl) : NoOwnership;
        sym.ownershipId = declOid;
        // spec/61 §6.3 (systemic value-semantics): a value-model local declared from a sharing VIEW
        // (`decl [x, Model, {at:..}]` / `{obj.field}` / a container accessor) is a VALUE — it must
        // become an INDEPENDENT deep copy, not a shallow alias of the container's inline list/map
        // heap. Otherwise, when x is later dropped, returned, or stored, its shared buffers are freed
        // twice with the container's own drop (the pervasive drops-on ZoneEntry/PlayerState double-
        // free class). We deep-copy at the DECL (see the value-model init store below) and mark it
        // owned (modelOwnedInit), so it is dropped exactly once at scope exit. Read-only views pay a
        // copy; escapes (return/store) then just move an already-independent owned value.
        // NOTE: full value-semantics deep-copy-at-decl was tried and reverted — 9rooms code relies
        // on view-in-place mutation (`myc = at(..); apply_buff(myc)` mutates the source), which a
        // deep copy breaks (enchantment_picker), plus a per-read perf cost. We keep the view SHARED
        // and only deep-copy at genuine ESCAPE points (return/set/idx-store), tainting via is_view_alias.
        // DEFERRED / to be REPLACED — doc/spec61_inline_value_model_release_plan_2026-09-24.md (§9.2/§9.4):
        // the target contract is CopyRetain at THIS decl (own inline copy; container fields retained =
        // incref → still shared, so add_buff visibility is preserved; scalar fields independent), which
        // then makes element release (remove/clear/pop) safe. is_view_alias is to be removed as an
        // ownership source (replaced by OwnershipPlan provenance). Red contract tests:
        // tests/_inline_model_red/ (50_share_semantics already green; 49 leaks until Paket 5).
        if (ctx.lifetimeDropsEnabled && decl->initialValue) {
            auto tciDecl = ctx.classes.find(decl->typeName);
            if (tciDecl != ctx.classes.end() && tciDecl->second.hasHeapFields && tciDecl->second.serNodesVar != nullptr) {
                Expr* const iv = decl->initialValue.get();
                if ((dynamic_cast<AtExpr*>(iv)) != nullptr) {
                    sym.is_view_alias = true;
                } else if (auto* const ve = dynamic_cast<VariableExpr*>(iv); ve != nullptr) {
                    if (ve->name.find('.') != std::string::npos || ve->name.find('<') != std::string::npos) {
                        sym.is_view_alias = true;
                    }
                    else {
                        // spec/61 §7: copy from another LOCAL — member-wise, with an incref
                        // per shared field.  Without the incref the next member store of the
                        // copy frees the original's string (probe
                        // tests/test_value_model_copy_share.aiml).  Lockstep: freshOwned in
                        // ownership_analyzer.cpp and the two retain sites below.
                        sym.is_copy_retain = true;
                    }
                } else if (auto* const ce = dynamic_cast<CallExpr*>(iv); ce != nullptr) {
                    const std::string& fn = ce->functionName;
                    const size_t dp = fn.rfind('.');
                    std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                    if ((sn == "at" || sn == "get" || sn == "first" || sn == "last")
                        && !ctx.ownsReturnMatches(sn, decl->typeName)) {
                        sym.is_view_alias = true;
                    }
                } else {
                    // No other case.
                }
            }
        }
        ctx.symbol_table[decl->varName] = sym;

        // spec/61 (A2+A3): a FRESH value-model local with heap fields owns an independent heap
        // → register a scope-exit drop. Safe now that A3 move-detection removes the drop if the
        // local is later consumed (push/return/store). Excludes ptr<T>/ref<T> (box/borrow) and
        // `persistent`. Two owned-model INIT forms (kv.get_copy is registered separately below):
        //   • no initializer (populated later), and
        //   • a call to an `owns_return: true` function — return-ownership for VALUE models: the
        //     callee returns a freshly-built INDEPENDENT model (e.g. every RPC handler's
        //     `decl resp = svc.list(...)`); the caller owns it. Matched by the call's trailing
        //     identifier against ctx.ownsReturnFns (mirrors freshOwned). The address-based drop
        //     is valid even though the call stores into the alloca later — it fires at scope exit.
        bool modelOwnedInit = (decl->initialValue == nullptr);
        if (!modelOwnedInit && decl->initialValue) {
            if (auto* const mc = dynamic_cast<CallExpr*>(decl->initialValue.get()); mc != nullptr) {
                const std::string& fn = mc->functionName;
                // spec/61 §5.1: `{ clone: X }` / `{ copy: X }` yield a FRESH, INDEPENDENT owned
                // value → the local owns it and must free it at scope exit (else the cloned heap —
                // strings, containers, cloned tensors, shared sub-objects — leaks; probes 15/34).
                if (fn == "sys.clone" || fn == "sys.copy") { modelOwnedInit = true; }
                // spec/61 §4 (round5 Finding B): `sys.deserialize(json, "T")` decodes a fresh owned
                // value model whose ser_decode heap must be released at scope exit (else 71 B/call
                // leak, probe class2_deser). Lockstep with freshOwned in ownership_analyzer.cpp.
                if (fn == "sys.deserialize") { modelOwnedInit = true; }
                const size_t dp = fn.rfind('.');
                std::string shortName = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                if (ctx.ownsReturnMatches(shortName, decl->typeName)) { modelOwnedInit = true; }
            }
        }
        // spec/61 §5.4/§7 CopyRetain: a value-model materialised from a sharing VIEW (is_view_alias)
        // retains its shareable field handles below → it OWNS its own refs and must drop them at scope
        // exit (else release-old on a member-store frees a still-shared handle: mana_choice double-free,
        // endphase-crash). Lockstep with freshOwned (ownership_analyzer) + the retain below.
        if ((modelOwnedInit || sym.is_view_alias || sym.is_copy_retain) && decl->lifetime != "persistent"
            && decl->typeName.rfind("ptr<", 0) != 0
            && decl->typeName.rfind("ref<", 0) != 0
            && !ctx.cleanupStack.empty()) {
            auto ci = ctx.classes.find(decl->typeName);
            if (ci != ctx.classes.end() && ci->second.hasHeapFields && ci->second.serNodesVar != nullptr) {
                CompilerContext::ScopeDrop sd;
                sd.addr = unwrappedAlloca;
                sd.serNodes = ci->second.serNodesVar;
                sd.serNodesCount = ci->second.serNodesCount;
                sd.ownershipId = declOid;
                sd.debugName = decl->varName; sd.debugType = decl->typeName;
                ctx.cleanupStack.back().push_back(sd);
            }
        }

        // spec/61 Class 4 / spec/60 §3: an owned yaml_doc (yaml.parse / yaml.parse_file / a user call
        // returning ptr<yaml_doc>) is released at owner drop on every exit.
        if (decl->typeName == "ptr<yaml_doc>" && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled
            && !ctx.cleanupStack.empty() && !sym.is_global) {
            if (auto* const yc = dynamic_cast<CallExpr*>(decl->initialValue.get()); yc != nullptr) {
                CompilerContext::FunctionInfo* const yfi = resolveCallTarget(yc->functionName);
                if (yc->functionName == "yaml.parse" || yc->functionName == "yaml.parse_file"
                    || (yfi != nullptr && yfi->returnTypeName == "ptr<yaml_doc>")) {
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 13;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                }
            }
        }
        // spec/61 Class 4 / spec/76 §1.2: an owned json_doc (json.parse / json.parse_file or a user
        // call returning ptr<json_doc>) is released at owner drop on every exit (kind 24). A move
        // (return/push/store) erases the drop via consumeLocalDrop, exactly as for yaml_doc.
        if (decl->typeName == "ptr<json_doc>" && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled
            && !ctx.cleanupStack.empty() && !sym.is_global) {
            if (auto* const jc = dynamic_cast<CallExpr*>(decl->initialValue.get()); jc != nullptr) {
                CompilerContext::FunctionInfo* const jfi = resolveCallTarget(jc->functionName);
                if (jc->functionName == "json.parse" || jc->functionName == "json.parse_file"
                    || (jfi != nullptr && jfi->returnTypeName == "ptr<json_doc>")) {
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 24;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                }
            }
        }
        // spec/61 Class 4 / spec/43_1 §6: an owned gltf_image (tex.image(), scene.image_at() or a user call returning
        // gltf_image) is released at owner drop (kind 16); a move (return/push/store) erases the drop.
        if (decl->typeName == "gltf_image" && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled
            && !ctx.cleanupStack.empty() && !sym.is_global) {
            if (auto* const gc = dynamic_cast<CallExpr*>(decl->initialValue.get()); gc != nullptr) {
                const std::string& fnm = gc->functionName;
                const bool texImage = (fnm.size() > 6 && fnm.compare(fnm.size() - 6, 6, ".image") == 0)
                    || (fnm.size() > 9 && fnm.compare(fnm.size() - 9, 9, ".image_at") == 0);
                CompilerContext::FunctionInfo* const gfi = resolveCallTarget(fnm);
                if (texImage || (gfi != nullptr && gfi->returnTypeName == "gltf_image")) {
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 16;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                }
            }
        }
        // spec/43_2 §5.5 / spec/61 Class 4: a gl_texture from an owning constructor or a producer
        // call is released at owner drop (kind 17); other initialisers are borrows.
        if (decl->typeName == "gl_texture" && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled
            && !ctx.cleanupStack.empty() && !sym.is_global) {
            if (auto* const tc = dynamic_cast<CallExpr*>(decl->initialValue.get()); tc != nullptr) {
                const std::string& fnm = tc->functionName;
                const size_t dp = fnm.rfind('.');
                std::string shortName = (dp == std::string::npos) ? fnm : fnm.substr(dp + 1);
                const bool owning = fnm == "gl.load_texture" || fnm == "gl.create_texture"
                    || fnm == "gl.create_texture_format" || fnm == "gl.create_texture_f32"
                    || fnm == "gl.decode_texture" || shortName == "to_gl_texture"
                    || shortName == "color_texture"
                    || ctx.ownsReturnMatches(shortName, "gl_texture");
                if (owning) {
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 17;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                }
            }
        }
        // spec/61 Class 4: buffer/VAO locals own their slot, including moved-in
        // values and initially-null slots filled later. Parameters are borrowed.
        if ((decl->typeName == "gl_buffer" || decl->typeName == "gl_vao" || decl->typeName == "process")
            && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled
            && !ctx.cleanupStack.empty() && !sym.is_global && !decl->is_extern) {
            CompilerContext::ScopeDrop sd;
            sd.addr = unwrappedAlloca;
            sd.kind = decl->typeName == "gl_buffer" ? 20 : decl->typeName == "gl_vao" ? 21 : 22;
            sd.debugName = decl->varName; sd.debugType = decl->typeName;
            ctx.cleanupStack.back().push_back(sd);
        }
        // spec/43_5 §5 / spec/61 Class 4: a gl_cubemap from gl.create_cubemap or a producer call
        // is released at owner drop (kind 18).
        if ((decl->typeName == "gl_cubemap" || decl->typeName == "gl_timer_query") && decl->lifetime != "persistent" && ctx.lifetimeDropsEnabled
            && !ctx.cleanupStack.empty() && !sym.is_global) {
            if (auto* const cc = dynamic_cast<CallExpr*>(decl->initialValue.get()); cc != nullptr) {
                const std::string& fnm = cc->functionName;
                const size_t dp = fnm.rfind('.');
                std::string shortName = (dp == std::string::npos) ? fnm : fnm.substr(dp + 1);
                const bool query = decl->typeName == "gl_timer_query";
                if (query ? (fnm == "gl.create_timer_query" || ctx.ownsReturnMatches(shortName, "gl_timer_query"))
                          : (fnm == "gl.create_cubemap" || ctx.ownsReturnMatches(shortName, "gl_cubemap"))) {
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = query ? 19 : 18;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                }
            }
        }
        // spec/69 hashmap<K:V> (kind 23, Class 5 like chan): refcounted table, released at owner drop
        // on every exit; null-safe.  A copy from a named hashmap is retained (emitResourceBindTransfer).
        if (HashmapImpl::isHashmapType(decl->typeName)
            && ctx.memV3 && ctx.lifetimeDropsEnabled && decl->lifetime != "persistent" && !decl->is_extern
            && !ctx.cleanupStack.empty() && !sym.is_global) {
            CompilerContext::ScopeDrop sd;
            sd.addr = unwrappedAlloca;
            sd.kind = 23;
            sd.debugName = decl->varName; sd.debugType = decl->typeName;
            ctx.cleanupStack.back().push_back(sd);
        }
        // spec/61 Class 5 chan<T> (kind 15, atomic release) / Class 4 thread_handle (kind 14, detach if
        // unjoined + free): released at owner drop on every exit; null-safe.
        if ((decl->typeName == "thread_handle" || (decl->typeName.rfind("chan<", 0) == 0 && decl->typeName.back() == '>'))
            && ctx.memV3 && ctx.lifetimeDropsEnabled && decl->lifetime != "persistent" && !decl->is_extern
            && !ctx.cleanupStack.empty() && !sym.is_global) {
            CompilerContext::ScopeDrop sd;
            sd.addr = unwrappedAlloca;
            sd.kind = decl->typeName == "thread_handle" ? 14 : 15;
            sd.debugName = decl->varName; sd.debugType = decl->typeName;
            ctx.cleanupStack.back().push_back(sd);
        }
        // spec/61: OWNED box — `decl [box, ptr<T>, INIT]` where `box` owns the pointee → register
        // a kind-4 drop: deep-free the pointee (aiml_ser_free_decoded) then free the heap shell.
        // Removed by consumeLocalDrop when the box is MOVED (return/member-store/push/put — e.g.
        // get_base's own `return obj` keeps the transfer intact), and mayDrop-gated via the
        // ownership plan (freshOwned marks it Owned+Live) — the SAME safety the value-model drop
        // above relies on. Two INIT forms (MUST match freshOwned in ownership_analyzer.cpp):
        //   (1) `{ new: T }`               — locally calloc'd (visitNewExpr).
        //   (2) `{ call: fn(...) }` where fn is `owns_return: true` — the callee freshly allocated
        //       the box and transfers ownership to us (return-ownership; e.g. `cbase = get_base(...)`
        //       in compute_mkp). Matched by the call's trailing identifier against ctx.ownsReturnFns.
        // Restricted to a plain model/class with a ser-subtree; classgroup containers excluded.
        if (decl->initialValue && decl->lifetime != "persistent"
            && decl->typeName.rfind("ptr<", 0) == 0 && decl->typeName.back() == '>'
            && !ctx.cleanupStack.empty()) {
            bool ownedInit = dynamic_cast<NewExpr*>(decl->initialValue.get()) != nullptr;
            // spec/19 §Polymorphism + spec/61 §8: UPCAST of an owning pointer
            //   decl: [view, ptr<Iface>, owner]      (owner: ptr<Class>)
            // Until now this produced an OWNERLESS twin: `view` got no drop,
            // `owner` kept its own.  When passed on to a ptr<T> parameter
            // (§8: the argument is moved) the callee freed it AND the owner
            // once more -- double free, broken vtables afterwards (measured 2026-11-10 in
            // datacreatures: crash on hover, tests/test_iface_upcast_param.aiml).
            // The right thing is the HANDOVER: `view` becomes the owner, `owner` loses
            // its drop -- one owner, one free.
            bool transferFromLocal = false;
            if (!ownedInit && ctx.lifetimeDropsEnabled) {
                std::string declInner = decl->typeName.substr(4, decl->typeName.size() - 5);
                if (ctx.interfaces.count(declInner) != 0) {
                    if (auto* const ve = dynamic_cast<VariableExpr*>(decl->initialValue.get()); ve != nullptr) {
                        if (ve->name.find('.') == std::string::npos && ve->name.find('<') == std::string::npos) {
                            auto sit = ctx.symbol_table.find(ve->name);
                            if (sit != ctx.symbol_table.end() && sit->second.ir_alloca_inst != nullptr
                                && sit->second.typeName.rfind("ptr<", 0) == 0) {
                                llvm::Value* const srcAddr =
                                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(sit->second.ir_alloca_inst));
                                for (auto& frame : ctx.cleanupStack) {
                                    for (auto& sd : frame) {
                                        if (sd.addr == srcAddr && (sd.kind == 4 || sd.kind == 5))
                                            { ownedInit = true; transferFromLocal = true; }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (!ownedInit) {
                if (auto* const c = dynamic_cast<CallExpr*>(decl->initialValue.get()); c != nullptr) {
                    const std::string& fn = c->functionName;
                    const size_t dp = fn.rfind('.');
                    std::string shortName = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                    ownedInit = ctx.ownsReturnMatches(shortName, decl->typeName);   // collision guard (handlers.get)
                }
            }
            if (ownedInit) {
                std::string boxed = decl->typeName.substr(4, decl->typeName.size() - 5);
                auto bi = ctx.classes.find(boxed);
                auto ii = ctx.interfaces.find(boxed);
                // spec/57/58: a cascade_class instance owns only its shell (the cascade rows are a
                // shared borrow) → release the shell alone at owner drop (kind 11, every path).
                if (ctx.cascadeClasses.count(boxed) != 0 && dynamic_cast<NewExpr*>(decl->initialValue.get()) != nullptr
                    && ctx.lifetimeDropsEnabled && !ctx.cleanupStack.empty()) {
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 11;
                    if (bi != ctx.classes.end() && bi->second.hasHeapFields && bi->second.serNodesVar != nullptr) {
                        sd.serNodes = bi->second.serNodesVar;          // its own fields (blk share)
                        sd.serNodesCount = bi->second.serNodesCount;
                    }
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                }
                if (ctx.isUnionType(boxed)) {
                    // spec/78 §1: an owning ptr<Union> local owns its heap box. Register a
                    // kind-25 drop that tag-dispatches the free: deep-free the active variant's
                    // model (its own serNodes, recursive per spec/61 §7) then free the box shell.
                    // The union name travels in debugType (decl->typeName, e.g. ptr<Shape>).
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 25;
                    sd.ownershipId = declOid;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                } else if (bi != ctx.classes.end() && bi->second.hasHeapFields && bi->second.serNodesVar != nullptr
                    && bi->second.type != nullptr && ctx.classGroupContainers.count(boxed) == 0
                    // spec/58: cascade_class instances borrow the shared, loaded-once cascade buffer
                    // (every `new` points at the same global rows) → a box-drop double-frees it.
                    // Must stay in lockstep with freshOwned in ownership_analyzer.cpp.
                    && ctx.cascadeClasses.count(boxed) == 0) {
                    // Concrete class box → kind-4 (static serNodes deep-free + shell free).
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 4;
                    sd.serNodes = bi->second.serNodesVar;
                    sd.serNodesCount = bi->second.serNodesCount;
                    sd.ownershipId = declOid;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                } else if (ii != ctx.interfaces.end() && ii->second.fatPtrType != nullptr) {
                    // Interface fat-pointer box (e.g. get_base → ptr<CardBase>) → kind-5:
                    // dispatch the concrete type's __free_<Class> via the vtable's trailing slot.
                    // (Only the owns_return CALL form reaches here — you cannot `{ new: Iface }`.)
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 5;
                    sd.fatPtrType = static_cast<llvm::Type*>(ii->second.fatPtrType);
                    sd.ifaceMethodCount = static_cast<int>(ii->second.methods.size());
                    sd.ownershipId = declOid;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                } else if (bi != ctx.classes.end() && bi->second.type != nullptr
                           && ctx.classGroupContainers.count(boxed) == 0
                           && ctx.cascadeClasses.count(boxed) == 0) {
                    // spec/61 §6.2 (round8 §4): a POD box — a plain class with NO heap fields
                    // (serNodesVar == null) — still OWNS its outer heap allocation. Register a
                    // SHELL-ONLY kind-4 drop (serNodes null → emitScopeDrop skips the field
                    // deep-free, just frees the box). Without this the `new` allocation leaked
                    // (pod_box: 4 B/instance). Safe now that borrow-escape into an owning ptr
                    // member is a hard error (no aliased second owner). classgroup/cascade excluded.
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.kind = 4;
                    sd.serNodes = nullptr;
                    sd.serNodesCount = 0;
                    sd.ownershipId = declOid;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                } else {
                    // No other case.
                }
                // Complete the handover: the source loses its drop, otherwise
                // both would free (see transferFromLocal above).
                if (transferFromLocal) { consumeLocalDrop(decl->initialValue.get(), false); }
            }
        }

        // spec/61 §7: EVERY managed string local owns its value → register a null-safe kind-1
        // decref-drop (managedStringSlot). The slot invariant "null | one owned RC ref" is enforced
        // by the init-store normalisation below (dup a borrow / move an owned temp) and by
        // visitSetStmt (assign_copy/move) + committed-move nulling (consumeLocalDrop). A no-init slot
        // is null → decref(null) no-op. Excludes persistent/extern/pre-promoted-global (not managed).
        const bool managedStringDecl = kManagedStringLocals && decl->typeName == "string"
            && decl->lifetime != "persistent" && !decl->is_extern && !isPrePromotedGlobal;
        if (managedStringDecl && !ctx.cleanupStack.empty()) {
            CompilerContext::ScopeDrop sd;
            sd.addr = unwrappedAlloca;
            sd.kind = 1;
            sd.ownershipId = declOid;
            sd.managedStringSlot = true;
            sd.debugName = decl->varName; sd.debugType = decl->typeName;
            ctx.cleanupStack.back().push_back(sd);
        } else if (!kManagedStringLocals && decl->typeName == "string" && decl->lifetime != "persistent"
                   && !ctx.cleanupStack.empty()) {
            // Managed model OFF → T1-era gate: only INTERPOLATION or producer/text_value-call string
            // inits own a fresh RC string that must be decref'd (a literal/borrow must NOT be dropped).
            bool ownedStringInit =
                decl->initialValue && (dynamic_cast<StringInterpolationExpr*>(decl->initialValue.get())) != nullptr;
            if (!ownedStringInit && decl->initialValue) {
                if (auto* const sc = dynamic_cast<CallExpr*>(decl->initialValue.get()); sc != nullptr) {
                    const std::string& fn = sc->functionName;
                    const size_t dp = fn.rfind('.');
                    std::string shortName = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                    if (shortName == "text_value" || shortName == "dropdown_value"
                        || ctx.ownsReturnMatches(shortName, decl->typeName)) {
                        ownedStringInit = true;
                    }
                }
            }
            if (ownedStringInit) {
                CompilerContext::ScopeDrop sd;
                sd.addr = unwrappedAlloca;
                sd.kind = 1;
                sd.ownershipId = declOid;
                sd.debugName = decl->varName; sd.debugType = decl->typeName;
                ctx.cleanupStack.back().push_back(sd);
            }
        } else {
            // No other case.
        }

        // spec/61 (A2/A3): a FRESH list<T> value-local owns its malloc'd data buffer → register
        // a list-drop (aiml_list_free frees the buffer; for list<string> it decref's each
        // element, which push MOVED in — see list_impl.cpp).  Two owned-init forms (MUST match
        // freshOwned in ownership_analyzer.cpp):
        //   • no initializer (empty list initList'd above, then populated by push), and
        //   • a call to an `owns_return: true` (producer) function — return-ownership for LISTS:
        //     the callee returns a freshly-built INDEPENDENT list (e.g. active_match_ids /
        //     take_gone_players → list<string>); the caller owns it. Matched by the call's
        //     trailing identifier against ctx.ownsReturnFns (mirrors the model/box cases).
        //     (assignment / at / get inits may alias a view and are left to leak = safe).
        // A3 move-detection removes this drop if the list is later pushed/returned/stored.
        bool listOwnedInit = (decl->initialValue == nullptr);
        if (!listOwnedInit && decl->initialValue) {
            if (auto* const lc = dynamic_cast<CallExpr*>(decl->initialValue.get()); lc != nullptr) {
                const std::string& fn = lc->functionName;
                const size_t dp = fn.rfind('.');
                std::string shortName = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                if (ctx.ownsReturnMatches(shortName, decl->typeName)) { listOwnedInit = true; }
            }
        }
        if (decl->typeName.rfind("list<", 0) == 0 && decl->typeName.back() == '>'
            && listOwnedInit && decl->lifetime != "persistent"
            && !decl->is_extern && !ctx.cleanupStack.empty()) {
            std::string elemName = decl->typeName.substr(5, decl->typeName.length() - 6);
            CompilerContext::ScopeDrop sd;
            sd.addr = unwrappedAlloca;
            sd.kind = 2;
            if (elemName == "string") {
                sd.elemKind = 1;                       // decref each element char*
            } else if (ctx.isRefcountModel(elemName)) {
                // AIML v2 P3: list<Model> stores %M* references → decref each element (elemKind 3).
                // Bare-class key (a memV3 shared<T> elem name is wrapped; v2 is already bare).
                std::string bareElem = elemName;
                if (bareElem.rfind("shared<", 0) == 0 && bareElem.back() == '>') {
                    bareElem = bareElem.substr(7, bareElem.size() - 8);
                }
                auto ci = ctx.classes.find(bareElem);
                sd.elemKind = 3;
                if (ci != ctx.classes.end()) { sd.serNodes = ci->second.serNodesVar; sd.serNodesCount = ci->second.serNodesCount; }
                sd.elemSize = ctx.ptrStride();         // pointer stride (spec/61 §5.7)
            } else {
                // list<Model> whose element type carries heap fields → free each element's
                // heap (elemKind 2) using the class's serNodes + struct stride. Otherwise a
                // plain scalar/POD element list → just free the data buffer (elemKind 0).
                auto ci = ctx.classes.find(elemName);
                if (ci != ctx.classes.end() && ci->second.hasHeapFields
                    && ci->second.serNodesVar != nullptr && ci->second.type != nullptr) {
                    sd.elemKind = 2;
                    sd.serNodes = ci->second.serNodesVar;
                    sd.serNodesCount = ci->second.serNodesCount;
                    sd.elemSize = static_cast<int64_t>(ctx.module().getDataLayout().getTypeAllocSize(ci->second.type));
                } else {
                    sd.elemKind = 0;                   // scalar/POD: free the buffer only
                }
            }
            sd.ownershipId = declOid;
            sd.debugName = decl->varName; sd.debugType = decl->typeName;
            ctx.cleanupStack.back().push_back(sd);
        }

        // spec/61 §8 (map-drop DEFERRED — MapImpl audit required): aiml_map_free + kind-3
        // emission exist, and map.put now moves temps (consumeStringTemp, so a map<string:*>
        // build is UAF-free = a safe leak). But REGISTERING the drop here still trips an
        // "Invalid read of size 1" inside aiml_map_free's occ walk once the map has GROWN
        // (initial cap 4 → 8 → 16 within a build loop) — the occ/keys/vals layout after
        // grow/rehash does not match the simple [0,capacity) occupancy assumption (§8.2).
        // No measured map leak → left OFF until the grow/rehash occ semantics are audited and
        // a valgrind map probe (empty / one / many / collisions / rehash) is green.

        // spec/61 §5.6 (memV3): a dyn_array<T> local is a Class-4 unique buffer that OWNS its single
        // malloc → register a scope-default free (kind 9 = free(ptr)). `.free` nulls the slot so this
        // drop is a null no-op (no double free). Owned when init is a `new_array` (the alloc site).
        if (ctx.memV3 && decl->typeName.rfind("dyn_array<", 0) == 0 && decl->typeName.back() == '>'
            && decl->initialValue && dynamic_cast<NewArrayExpr*>(decl->initialValue.get()) != nullptr
            && decl->lifetime != "persistent" && !decl->is_extern && !ctx.cleanupStack.empty()) {
            CompilerContext::ScopeDrop sd;
            sd.addr = unwrappedAlloca;
            sd.kind = 9;                 // raw heap pointer → free(load(slot))
            sd.ownershipId = declOid;
            sd.debugName = decl->varName; sd.debugType = decl->typeName;
            ctx.cleanupStack.back().push_back(sd);
        }
        // spec/61 class 4: an iterator<T> local owns its iterator → released at owner drop (kind 10);
        // `free` is an early release that nulls the slot, a call argument moves it into the callee.
        if (decl->typeName.rfind("iterator<", 0) == 0 && decl->initialValue
            && decl->lifetime != "persistent" && !decl->is_extern && !ctx.cleanupStack.empty()) {
            CompilerContext::ScopeDrop sd;
            sd.addr = unwrappedAlloca;
            sd.kind = 10;
            sd.debugName = decl->varName; sd.debugType = decl->typeName;
            ctx.cleanupStack.back().push_back(sd);
        }
    }

    LOG_DEBUG("Compiled AST Decl: " + decl->varName + " of " + decl->typeName);

    if (!decl->initialValue) {
        auto classIt = ctx.classes.find(decl->typeName);
        if (classIt != ctx.classes.end() && !classIt->second.isBuiltin && classIt->second.type != nullptr) {
            std::vector<std::pair<std::string, CompilerContext::StructMember>> orderedMembers;
            orderedMembers.reserve(classIt->second.members.size());
            for (const auto& [memberName, member] : classIt->second.members) {
                orderedMembers.push_back({memberName, member});
            }
            std::sort(orderedMembers.begin(), orderedMembers.end(),
                      [](const auto& a, const auto& b) { return a.second.index < b.second.index; });

            for (const auto& [memberName, member] : orderedMembers) {
                if (!member.initValue) { continue; }
                // spec/61 §5 (memV3): a CONTAINER field (list/map/buffer) was already given a valid
                // empty HANDLE by initClassContainerMembers. A scalar default (e.g. the `""` placeholder
                // used because `[]` at field position 2 breaks the field parser) must NOT be applied —
                // storing a string pointer over the handle slot clobbers the handle (leak) and turns the
                // field into a bogus handle → the next set/access frees a string as a handle → SIGSEGV
                // (test_db_indexed_list_field). Leave the empty handle in place.
                {
                    const std::string& mtn = member.typeName;
                    const bool isContainerField = (mtn.rfind("list<", 0) == 0 && mtn.back() == '>')
                        || (mtn.rfind("map<", 0) == 0 && mtn.back() == '>')
                        || mtn == "buffer" || (mtn.rfind("buffer<", 0) == 0 && mtn.back() == '>')
                        || (mtn.rfind("chan<", 0) == 0 && mtn.back() == '>')
                        || HashmapImpl::isHashmapType(mtn);
                    if (ctx.memV3 && isContainerField) { continue; }
                }
                IRValue* const fieldInitV = visitExpression(member.initValue.get());
                if (fieldInitV == nullptr) {
                    LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "Failed to evaluate default value for member '" +
                              memberName + "' of type '" + decl->typeName + "'");
                    continue;
                }
                llvm::Value* const initVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(fieldInitV));
                if (initVal == nullptr) {
                    LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "Null LLVM value for default member '" +
                              memberName + "' of type '" + decl->typeName + "'");
                    continue;
                }
                llvm::Value* const fieldPtr = ctx.builder.CreateStructGEP(classIt->second.type,
                                                                    unwrappedAlloca,
                                                                    member.index,
                                                                    memberName + "_default_gep");
                // spec/61: for a no-init value model, initClassContainerMembers already default-init'd
                // this field (dup'ing a string default into the slot). This loop re-applies the same
                // default → for a STRING member it would overwrite the prior dup and LEAK it (probe 15
                // Graph.title). Release the old managed string before the overwrite (memV3; the slot
                // holds initClassContainerMembers' dup or null — decref is null-safe).
                if (ctx.memV3 && member.typeName == "string") {
                    llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                    llvm::Value* const oldv = ctx.builder.CreateLoad(i8p, fieldPtr, "str_default_old");
                    coerceOrStoreFieldDefault(ctx, fieldPtr, member, initVal);
                    llvm::Function* const dc = ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8p});
                    static_cast<void>(ctx.builder.CreateCall(dc, { oldv }));
                    continue;
                }
                coerceOrStoreFieldDefault(ctx, fieldPtr, member, initVal);
            }
        }
    }
    
    if (decl->initialValue) {
        if (rejectVoidCallInit(ctx, decl->initialValue.get(),
                "cannot initialize '" + decl->varName + "' of type '" + decl->typeName + "'",
                decl->sourceNode)) {
            return;
        }
        if (rejectSysEnvInit(ctx, decl->initialValue.get(), decl->typeName,
                "cannot initialize '" + decl->varName + "' of type '" + decl->typeName + "'",
                decl->sourceNode)) {
            return;
        }
        // Map literal: decl: [name, map<K:V>, {"k1": v1, "k2": v2, ...}]
        // Map is already alloc'd above (initMap); emit one put per entry.
        if (tName.rfind("map<", 0) == 0 && tName.back() == '>') {
            if (auto* const dictLit = dynamic_cast<DictLiteralExpr*>(decl->initialValue.get()); dictLit != nullptr) {
                if (!dictLit->entriesExpr.empty()) {
                    std::string inner = tName.substr(4, tName.length() - 5);
                    const size_t colon = inner.find(':');
                    if (colon != std::string::npos) {
                        std::string kName = inner.substr(0, colon);
                        std::string vName = inner.substr(colon + 1);
                        llvm::Type* const kTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(kName)));
                        llvm::Type* const vTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(vName)));
                        if (kTy != nullptr && vTy != nullptr) {
                            auto* const mapStructTy = MapImpl::getMapStructType(ctx, kTy, vTy);
                            for (auto& [keyStr, valExpr] : dictLit->entriesExpr) {
                                llvm::Value* kVal = nullptr;
                                if (kName == "string") {
                                    kVal = ctx.builder.CreateGlobalString(keyStr, "mlit_k");
                                } else if (kName == "i32") {
                                    kVal = ctx.builder.getInt32(static_cast<int32_t>(std::stoll(keyStr)));
                                } else if (kName == "i64") {
                                    kVal = ctx.builder.getInt64(std::stoll(keyStr));
                                } else if (ctx.enums.count(kName) != 0 || ctx.enums.count(ctx.qualify(kName)) != 0) {
                                    /* Enum-typed key — resolve the string
                                     * (e.g. "flying") to its integer value
                                     * via the enum's value map. */
                                    const auto& enumVals = (ctx.enums.count(kName) != 0)
                                        ? ctx.enums[kName]
                                        : ctx.enums[ctx.qualify(kName)];
                                    auto it = enumVals.find(keyStr);
                                    if (it == enumVals.end()) {
                                        LOG_ERROR(ctx.fmtLoc(decl->sourceNode)
                                            + "map literal: enum '" + kName
                                            + "' has no value named '" + keyStr + "'");
                                        continue;
                                    }
                                    kVal = ctx.builder.getInt32(static_cast<int32_t>(it->second));
                                } else {
                                    LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "map literal: key type '" + kName + "' not supported yet");
                                    continue;
                                }
                                IRValue* const vv = visitExpression(valExpr.get());
                                if (vv == nullptr) { continue; }
                                llvm::Value* v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(vv));
                                if (vTy->isIntegerTy() && v->getType()->isIntegerTy() && v->getType() != vTy) {
                                    v = ctx.builder.CreateZExtOrTrunc(v, vTy, "mlit_v");
                                } else if (vTy->isFloatingPointTy() && v->getType()->isFloatingPointTy() && v->getType() != vTy) {
                                    v = ctx.builder.CreateFPCast(v, vTy, "mlit_v");
                                } else {
                                    // No other case.
                                }
                                MapImpl::put(ctx, unwrappedAlloca, kVal, v, mapStructTy, vName == "string");
                            }
                            return; // done — skip normal expression init
                        }
                    }
                }
            }
        }
        // hashmap literal: decl: [name, hashmap<K:V>, {k1: v1, ...}] — table created above, one put per entry.
        if (HashmapImpl::isHashmapType(tName)) {
            if (auto* const dictLit = dynamic_cast<DictLiteralExpr*>(decl->initialValue.get()); dictLit != nullptr) {
                HashmapImpl::Kinds hk = HashmapImpl::kinds(ctx, tName, false);
                for (auto& [keyStr, valExpr] : dictLit->entriesExpr) {
                    llvm::Value* kVal = nullptr;
                    if (hk.key == 0) {
                        kVal = ctx.builder.CreateGlobalString(keyStr, "hlit_k");
                    } else if (ctx.enums.count(hk.keyName) != 0 || ctx.enums.count(ctx.qualify(hk.keyName)) != 0) {
                        const auto& enumVals = ctx.enums.count(hk.keyName) != 0 ? ctx.enums[hk.keyName]
                                                                            : ctx.enums[ctx.qualify(hk.keyName)];
                        auto it = enumVals.find(keyStr);
                        if (it == enumVals.end()) {
                            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "hashmap literal: enum '" + hk.keyName +
                                      "' has no value named '" + keyStr + "'");
                            continue;
                        }
                        kVal = ctx.builder.getInt64(it->second);
                    } else {
                        try { kVal = ctx.builder.getInt64(std::stoll(keyStr)); }
                        catch (...) {
                            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "hashmap literal: key '" + keyStr + "' is not an integer");
                            continue;
                        }
                    }
                    IRValue* const vv = visitExpression(valExpr.get());
                    if (vv == nullptr) { continue; }
                    bool known = true;
                    static_cast<void>(HashmapImpl::method(ctx, tName, unwrappedAlloca, "set",
                                        {kVal, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(vv))}, known));
                }
                return; // done — skip normal expression init
            }
        }
        // Buffer literal: decl: [name, buffer<T>, [v1, v2, ...]]
        // Buffer is already alloc'd above; emit one write per element.
        auto* const bufLit = dynamic_cast<BufferLiteralExpr*>(decl->initialValue.get());
        if (bufLit != nullptr && tName.rfind("list<", 0) == 0 && !bufLit->elements.empty()) {
            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) + "list literal: '" + decl->varName +
                      "' is not a local or global list handle (memV3); push the elements instead");
            return;
        }
        if (bufLit != nullptr) {
            std::string elemName = tName.substr(7, tName.size() - 8); // strip "buffer<" + ">"
            llvm::Type* const elemTy = ctx.getLLVMType(elemName);
            for (auto& elem : bufLit->elements) {
                IRValue* const val = visitExpression(elem.get());
                if (val == nullptr) { continue; }
                llvm::Value* v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                if (elemTy != nullptr && v->getType() != elemTy) {
                    if (elemTy->isFloatingPointTy() && v->getType()->isFloatingPointTy()) {
                        v = ctx.builder.CreateFPCast(v, elemTy, "fp_cast");
                    }
                    else if (elemTy->isIntegerTy() && v->getType()->isIntegerTy()) {
                        v = ctx.builder.CreateZExtOrTrunc(v, elemTy, "int_cast");
                    } else {
                        // no other case
                    }
                }
                BufferImpl::write(ctx, unwrappedAlloca, v, elemTy != nullptr ? elemTy : v->getType());
            }
            return; // done — skip normal expression init
        }

        ctx.deserializeTargetType = decl->typeName;
        // spec/04_1 §3 + §7a: the declared type is the context that types the real literals in
        // the initialiser, so `decl: [rate, f64, { "/": [1.0, 3.0] }]` divides in f64 instead of
        // dividing in f32 and widening the already-rounded result.
        llvm::Type* const savedLitTy = ctx.floatLitTy;
        llvm::Type* const savedResTy = ctx.floatResultTy;
        if (decl->typeName == "f64")      { ctx.floatLitTy = ctx.builder.getDoubleTy(); }
        else if (decl->typeName == "f32") { ctx.floatLitTy = ctx.builder.getFloatTy(); } else {
            // No other case.
        }
        if (ctx.floatLitTy != savedLitTy) { ctx.floatResultTy = ctx.floatLitTy; }   // spec/43_0 §7.1
        IRValue* initVal = visitExpression(decl->initialValue.get());
        ctx.floatLitTy = savedLitTy;
        ctx.floatResultTy = savedResTy;
        ctx.deserializeTargetType.clear();

        // Create a DERIVED form from a BASE value (spec/15 "Model
        // Inheritance": the base's fields lie in memory as a prefix).
        // The general path copies `sizeof(TARGET)` bytes from a SMALLER
        // source -- it reads past its end, and the garbage lands in
        // the derived form's own fields: an i32 read 0, a
        // string empty, a list handle crashed with SIGSEGV
        // (measured 2026-11-21 in datacreatures, `SkillProfile`).
        // So: copy only the shared prefix and set up the OWN fields
        // the way a `decl` without an initialiser would.
        // Regression: tests/test_model_init_from_base.aiml
        if (initVal != nullptr && !isPrePromotedGlobal) {
            std::string srcTypeName = declaredTypeOfExpr(decl->initialValue.get());
            // A variable with a VALUE type reports itself there as `ptr<T>` (a
            // class instance behaves like a pointer at the argument) -- the
            // wrapper has to go here, otherwise the lookup never finds the type.
            if ((srcTypeName.rfind("ptr<", 0) == 0 || srcTypeName.rfind("ref<", 0) == 0)
                && !srcTypeName.empty() && srcTypeName.back() == '>') {
                srcTypeName = srcTypeName.substr(4, srcTypeName.size() - 5);
            }
            auto dstIt = ctx.classes.find(decl->typeName);
            auto srcIt = ctx.classes.find(srcTypeName);
            llvm::Value* const initRawB = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal));
            if (!srcTypeName.empty() && srcTypeName != decl->typeName
                && dstIt != ctx.classes.end() && srcIt != ctx.classes.end()
                && dstIt->second.isModel && srcIt->second.isModel
                && srcIt->second.type != nullptr && dstIt->second.type != nullptr
                && initRawB != nullptr
                && modelIsAncestor(ctx, decl->typeName, srcTypeName)) {
                // Depending on the expression, evaluation yields a POINTER to the
                // source or the struct value itself -- a value is first put into
                // a temporary slot so that there is something to copy.
                llvm::Value* srcPtr = initRawB;
                if (!initRawB->getType()->isPointerTy()) {
                    if (initRawB->getType() != srcIt->second.type) { /* fremde Form */ }
                    llvm::IRBuilder<> tmpB(&ctx.builder.GetInsertBlock()->getParent()->getEntryBlock(),
                                           ctx.builder.GetInsertBlock()->getParent()->getEntryBlock().begin());
                    llvm::Value* const spill = tmpB.CreateAlloca(initRawB->getType(), nullptr, "basis_spill");
                    static_cast<void>(ctx.builder.CreateStore(initRawB, spill));
                    srcPtr = spill;
                }
                const uint64_t srcSize = ctx.module().getDataLayout()
                                       .getTypeAllocSize(srcIt->second.type);
                llvm::Type* const ptrTyB = llvm::PointerType::get(ctx.context, 0);
                llvm::Function* const mcfB = ctx.getFunction(
                    "memcpy", ptrTyB, {ptrTyB, ptrTyB, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(mcfB, {
                    unwrappedAlloca, srcPtr, ctx.getSizeConst(srcSize)
                }));
                // The limit is the source's HIGHEST field index plus one --
                // not the number of its members: for an inherited model `members`
                // only lists the OWN fields, but the indices continue
                // past the inherited prefix.  With the count as the
                // limit, fields of the source were set up fresh and arrived
                // empty (icon_path, outcome_tags -- measured 2026-11-21 in the
                // datacreatures gate).
                uint32_t ownFrom = 0;
                for (const auto& [sm_name, sm] : srcIt->second.members) {
                    if (sm.index + 1 > ownFrom) { ownFrom = static_cast<unsigned>((sm.index + 1)); }
                }
                // The copy SHARES the prefix's strings and lists with
                // the source.  Without a ref count of its own the source frees them at
                // the end of the block, and the copy is left empty -- in the
                // datacreatures gate `icon_path` and `outcome_tags` arrived empty,
                // and the run ended with SIGABRT (2026-11-21).  The
                // SOURCE's serialisation nodes describe exactly the
                // prefix, so they retain exactly the right thing.
                if (srcIt->second.hasHeapFields && srcIt->second.serNodesVar != nullptr) {
                    llvm::Type* const ptrTyR = llvm::PointerType::get(ctx.context, 0);
                    llvm::Function* const rf = ctx.getFunction("aiml_ser_retain", ctx.builder.getVoidTy(),
                        {ptrTyR, ptrTyR, ctx.builder.getInt32Ty()});
                    static_cast<void>(ctx.builder.CreateCall(rf, { unwrappedAlloca, srcIt->second.serNodesVar,
                        ctx.builder.getInt32(srcIt->second.serNodesCount) }));
                }
                initClassContainerMembers(unwrappedAlloca, decl->typeName, ownFrom);
                // And because the copy now holds rights of its own (prefix by
                // retaining, own fields fresh), it must be cleaned up when leaving
                // the block -- with the TARGET's nodes, which cover
                // both.
                if (decl->lifetime != "persistent" && !ctx.cleanupStack.empty()
                    && dstIt->second.hasHeapFields && dstIt->second.serNodesVar != nullptr) {
                    CompilerContext::ScopeDrop sd;
                    sd.addr = unwrappedAlloca;
                    sd.serNodes = dstIt->second.serNodesVar;
                    sd.serNodesCount = dstIt->second.serNodesCount;
                    sd.ownershipId =
                        (ctx.ownershipPlan != nullptr && ctx.ownershipPlan->declarations.count(decl) != 0)
                        ? ctx.ownershipPlan->declarations.at(decl) : NoOwnership;
                    sd.debugName = decl->varName; sd.debugType = decl->typeName;
                    ctx.cleanupStack.back().push_back(sd);
                }
                for (const auto& [memberName, member] : dstIt->second.members) {
                    if (member.index < ownFrom || !member.initValue) { continue; }
                    const std::string& mtn = member.typeName;
                    const bool isContainerField =
                           (mtn.rfind("list<", 0) == 0 && mtn.back() == '>')
                        || (mtn.rfind("map<", 0) == 0 && mtn.back() == '>')
                        || mtn == "buffer"
                        || (mtn.rfind("buffer<", 0) == 0 && mtn.back() == '>');
                    if (ctx.memV3 && isContainerField) { continue; }
                    IRValue* const fv = visitExpression(member.initValue.get());
                    if (fv == nullptr) { continue; }
                    llvm::Value* const iv2 = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(fv));
                    if (iv2 == nullptr) { continue; }
                    llvm::Value* const fp = ctx.builder.CreateStructGEP(
                        dstIt->second.type, unwrappedAlloca, member.index,
                        memberName + "_own_default_gep");
                    coerceOrStoreFieldDefault(ctx, fp, member, iv2);
                }
                return;
            }
        }
        // spec/61 §7: normalise a managed string local's init to "one owned RC ref". An owned temp
        // (interpolation/producer, in the stmt-temp list) is MOVED (stored as-is, then removed from
        // the temp list below). A BORROW (variable/member/at/non-producer call/literal) is DUPLICATED
        // so the slot owns an INDEPENDENT ref — dup reads only content, never a header before a
        // foreign address, and never aliases the source (whose own lifetime is unchanged).
        {
            const bool managedStringDeclInit = kManagedStringLocals && decl->typeName == "string"
                && decl->lifetime != "persistent" && !decl->is_extern && !isPrePromotedGlobal;
            if (ctx.lifetimeDropsEnabled && managedStringDeclInit && initVal != nullptr) {
                llvm::Value* const iv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal));
                const bool ownedTemp = iv != nullptr && inStringTempStack(ctx, iv);
                if (iv != nullptr && iv->getType()->isPointerTy() && !ownedTemp) {
                    llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                    if (ctx.memV3) {
                        // spec/61 §4: SHARE the borrow — the slot owns a shared ref, freed by its
                        // scope-drop decref.  §4.1: a source without a header (a buffer of the
                        // runtime) is copied instead, so the slot never holds foreign memory.
                        bool initIsLiteral = false;
                        if (auto* const lit = dynamic_cast<LiteralExpr*>(decl->initialValue.get()); lit != nullptr) { initIsLiteral = lit->type == "string"; }
                        if (!initIsLiteral) {   // a literal is static (rule 6): kept as is
                            llvm::Function* const sh = ctx.getFunction("aiml_str_share", i8p, {i8p});
                            initVal = ctx.ir_gen->wrap(ctx.builder.CreateCall(sh, { iv }, "managed_share"));
                        }
                    } else {
                        llvm::Function* const dup = ctx.getFunction("aiml_str_dup", i8p, {i8p});
                        initVal = ctx.ir_gen->wrap(ctx.builder.CreateCall(dup, { iv }, "managed_dup"));
                    }
                }
            }
        }
        // spec/61: a string temp used as a decl initializer is owned by the new local
        // (its scope-drop handles it) → remove it from the statement-temp decref list.
        if (initVal != nullptr) { consumeStringTemp(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal))); }
        if (initVal != nullptr) {
            // path: auto-intern so pointer identity == path equality
            if (decl->typeName == "path") {
                llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                llvm::Function* const internFn = ctx.getFunction("aiml_path_intern", i8p, {i8p});
                llvm::Value* const raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal));
                initVal = ctx.ir_gen->wrap(ctx.builder.CreateCall(internFn, {raw}, "path_init"));
            }
            // String → int coercion: decl: [x, i32/i64, "${str_var}"]
            // Null-safe: if pointer is null (missing KV key etc.) → returns 0 instead of crashing atoi(NULL)
            if ((decl->typeName == "i32" || decl->typeName == "i64") && !decl->typeName.empty()) {
                llvm::Value* const v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal));
                if (v->getType()->isPointerTy()) {
                    llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                    const bool is32 = (decl->typeName == "i32");
                    llvm::Type* const intTy = is32 ? ctx.builder.getInt32Ty() : ctx.builder.getInt64Ty();
                    llvm::Value* const zero = is32 ? ctx.builder.getInt32(0)
                                             : static_cast<llvm::Value*>(ctx.builder.getInt64(0));
                    llvm::Value* const isNull = ctx.builder.CreateIsNull(v, "str2i_null");
                    llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
                    llvm::BasicBlock* const nullBB  = llvm::BasicBlock::Create(ctx.context, "str2i_null_bb", parent);
                    llvm::BasicBlock* const okBB    = llvm::BasicBlock::Create(ctx.context, "str2i_ok",      parent);
                    llvm::BasicBlock* const mergeBB = llvm::BasicBlock::Create(ctx.context, "str2i_merge",   parent);
                    static_cast<void>(ctx.builder.CreateCondBr(isNull, nullBB, okBB));
                    ctx.builder.SetInsertPoint(nullBB);
                    static_cast<void>(ctx.builder.CreateBr(mergeBB));
                    ctx.builder.SetInsertPoint(okBB);
                    llvm::Function* const fn = is32 ? ctx.getFunction("atoi",  ctx.builder.getInt32Ty(), {i8p})
                                              : ctx.getFunction("atoll", ctx.builder.getInt64Ty(), {i8p});
                    llvm::Value* const callResult = ctx.builder.CreateCall(fn, {v}, is32 ? "str2i32_v" : "str2i64_v");
                    static_cast<void>(ctx.builder.CreateBr(mergeBB));
                    ctx.builder.SetInsertPoint(mergeBB);
                    llvm::PHINode* phi = ctx.builder.CreatePHI(intTy, 2, is32 ? "str2i32" : "str2i64");
                    phi->addIncoming(zero, nullBB);
                    phi->addIncoming(callResult, okBB);
                    initVal = ctx.ir_gen->wrap(phi);
                }
            }
            // buffer<u8>: handler returns a fresh alloca → memcpy struct content into target alloca
            if (decl->typeName.find("buffer<") == 0) {
                llvm::Type* const bufTy = ctx.getLLVMType("buffer");
                const uint64_t sz = ctx.module().getDataLayout().getTypeAllocSize(bufTy);
                llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                llvm::Function* const mcf = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(mcf, {
                    unwrappedAlloca,
                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal)),
                    ctx.getSizeConst(sz)
                }));
            } else if (decl->typeName.find("list<") == 0) {
                llvm::Value* const rawInitVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal));
                // `null` literal on a container slot would memcpy 16 bytes from
                // a null source — segfault at startup.  Global storage already
                // starts zeroed; just skip the no-op.  Common pattern:
                //   - decl: [xs, list<T>, null, { extern: true }]
                if (llvm::isa<llvm::ConstantPointerNull>(rawInitVal)) {
                    // skip — global is zero-initialised by linker
                } else if (rawInitVal->getType()->isPointerTy()) {
                    // Builtin handler returns alloca ptr → memcpy struct contents
                    llvm::StructType* const listStructTy = ListImpl::getListStructType(ctx);
                    const uint64_t sz = ctx.module().getDataLayout().getTypeAllocSize(listStructTy);
                    llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                    llvm::Function* const mcf = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                    static_cast<void>(ctx.builder.CreateCall(mcf, {
                        unwrappedAlloca,
                        rawInitVal,
                        ctx.getSizeConst(sz)
                    }));
                } else {
                    // User function returns list struct value → store directly
                    static_cast<void>(ctx.builder.CreateStore(rawInitVal, unwrappedAlloca));
                }
            } else {
                // For user-defined struct types (isBuiltin=false, real LLVM struct),
                // builtin handlers like next_event/next_rpc return an alloca pointer
                // to a temporary struct → memcpy into target alloca instead of store.
                // Only do this when: (1) target LLVM type is a struct, AND
                // (2) the initVal is a pointer type (i.e. an alloca ptr, not a struct value).
                llvm::Type* const declTy = ctx.getLLVMType(decl->typeName);
                llvm::Value* const initRaw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal));

                // Enforce kv.get / kv.get_copy ↔ decl-type pairing for class
                // value types with heap fields.  See doc/issue/kv_get_mutate_set_same_key_crash.md.
                //
                //   decl: [p, T,      kv.get_copy(k)]  → OK (deep-copy below)
                //   decl: [p, ref<T>, kv.get(k)]       → OK (zero-copy borrow, spec/61 §5.4)
                //   decl: [p, T,      kv.get(k)]       → ERROR
                //   decl: [p, ref<T>, kv.get_copy(k)]  → ERROR
                //
                // ptr<T> / primitive-only structs are excluded from the check
                // because their lifetime model is unaffected.
                if (ctx.kvGetCalled) {
                    const bool isPtrTarget = (decl->typeName.rfind("ptr<", 0) == 0 ||
                                        decl->typeName.rfind("ref<", 0) == 0)
                                       && decl->typeName.back() == '>';
                    std::string innerName = isPtrTarget
                        ? decl->typeName.substr(4, decl->typeName.size() - 5)
                        : decl->typeName;
                    auto ciIt2 = ctx.classes.find(innerName);
                    const bool isHeapClass = ciIt2 != ctx.classes.end() && ciIt2->second.hasHeapFields;
                    if (isHeapClass) {
                        if (ctx.kvGetCopy && isPtrTarget) {
                            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) +
                                "kv.get_copy must be assigned to a value-type, not " + decl->typeName.substr(0, 4) + innerName + ">. "
                                "Deep-copy is wasted on a borrow. "
                                "Use 'decl: [" + decl->varName + ", " + innerName + ", kv.get_copy(k)]' "
                                "or use 'kv.get' (without _copy) bound to ref<" + innerName + "> for a zero-copy borrow.");
                        } else if (!ctx.kvGetCopy && !isPtrTarget) {
                            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) +
                                "kv.get of struct '" + innerName + "' must be assigned to ref<" + innerName + "> (zero-copy borrow), "
                                "not to a value-type. A shallow memcpy into a value-type shares heap "
                                "pointers with the kv decoded_cache and crashes on mutate-and-set-same-key. "
                                "Use 'decl: [" + decl->varName + ", ref<" + innerName + ">, kv.get(k)]' "
                                "for a view, or 'decl: [" + decl->varName + ", " + innerName + ", kv.get_copy(k)]' "
                                "for an independent deep-copy.");
                        } else {
                            // No other case.
                        }
                    }
                    ctx.kvGetCalled = false;
                    ctx.kvGetValueType.clear();
                }

                // Interface upcast: decl: [s, ptr<Iface>, c] where c is a class
                // instance / ref<Class>.  The target is a fat pointer struct
                // {i8* obj, i8* vtbl}.  We need the SOURCE class name to look up
                // the __vtable_<Class>_<Iface> global. spec/61 §5.4: a `ref<Iface>`
                // target is the borrow form of the same upcast (upcasting a borrowed
                // concrete instance to an interface view) — handle it the same way;
                // resolveType gives both the same AimlFatPtr_<Iface> layout.
                if ((decl->typeName.rfind("ptr<", 0) == 0 || decl->typeName.rfind("ref<", 0) == 0)
                    && decl->typeName.back() == '>') {
                    std::string ifaceName = decl->typeName.substr(4, decl->typeName.size() - 5);
                    if (ctx.interfaces.count(ifaceName) != 0) {
                        // Resolve source class and raw object pointer.
                        std::string srcType;
                        llvm::Value* objPtr = initRaw;
                        if (auto* const varExpr = dynamic_cast<VariableExpr*>(decl->initialValue.get()); varExpr != nullptr) {
                            if (Symbol* const srcSym = resolveVariable(varExpr->name); srcSym != nullptr) {
                                srcType = srcSym->typeName;
                                if (objPtr != nullptr && !objPtr->getType()->isPointerTy()) {
                                    // By-value class instance: take its alloca address.
                                    objPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
                                        srcSym->ir_alloca_inst != nullptr ? srcSym->ir_alloca_inst
                                                               : ctx.ir_gen->wrap(srcSym->alloca_inst)));
                                    srcType = "ptr<" + srcType + ">";  // promote to ptr-form
                                }
                            }
                        } else if (auto* const ne = dynamic_cast<NewExpr*>(decl->initialValue.get()); ne != nullptr) {
                            // `decl: [s, ptr<Iface>, {new: Concrete}]` — upcast the fresh box directly.
                            if (ctx.classes.count(ne->typeName) != 0) { srcType = "ptr<" + ne->typeName + ">"; }
                        } else {
                            // No other case.
                        }
                        if (!srcType.empty() && objPtr != nullptr) {
                            auto* const fpTy = llvm::cast<llvm::StructType>(declTy);
                            llvm::Value* const fat = buildInterfaceUpcast(objPtr, srcType, fpTy);
                            if (fat != nullptr) {
                                static_cast<void>(ctx.builder.CreateStore(fat, unwrappedAlloca));
                                LOG_DEBUG("interface upcast: " + decl->varName + " as ptr<" + ifaceName + ">");
                                return;
                            }
                            LOG_ERROR(ctx.fmtLoc(decl->sourceNode) +
                                "class source '" + srcType + "' does not implement interface '" + ifaceName + "'");
                        }
                    }
                }

                if (declTy != nullptr && declTy->isStructTy() && initRaw != nullptr && initRaw->getType()->isPointerTy()) {
                    // `null` literal on a struct slot would memcpy `sizeof(T)`
                    // bytes from a null source — segfault at startup.  Global
                    // storage already starts zeroed; just skip the no-op.
                    // Common pattern: `- decl: [x, T, null, { extern: true }]`.
                    if (llvm::isa<llvm::ConstantPointerNull>(initRaw)) {
                        return;
                    }
                    // ctx.kvGetCopy is set when the initialValue was `kv.get(k, {copy: true})`.
                    // In that case, do a deep-copy (encode-then-decode roundtrip) instead of
                    // a flat memcpy so the destination's heap allocations (strings, list
                    // buffers, etc.) are INDEPENDENT of the kv decoded_cache.  Otherwise
                    // mutate-and-set-same-key crashes — see doc/issue/kv_get_mutate_set_same_key_crash.md.
                    auto ciIt = ctx.classes.find(decl->typeName);
                    const bool needsDeepCopy = ctx.kvGetCopy
                                         && ciIt != ctx.classes.end()
                                         && ciIt->second.hasHeapFields
                                         && ciIt->second.serNodesVar != nullptr;
                    llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                    if (needsDeepCopy) {
                        // Destination alloca is already zero-initialised (line 116).
                        // aiml_ser_deep_copy encodes src to a temp blob then decodes into dst,
                        // which malloc's fresh heap for every string/list/map/buffer field.
                        llvm::Function* const fn = ctx.getFunction("aiml_ser_deep_copy",
                            ctx.builder.getVoidTy(),
                            {ptrTy, ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                        static_cast<void>(ctx.builder.CreateCall(fn, {
                            unwrappedAlloca,
                            initRaw,
                            ciIt->second.serNodesVar,
                            ctx.builder.getInt32(ciIt->second.serNodesCount)
                        }));
                        // spec/61 (A2): this local now owns an INDEPENDENT heap (deep-copied)
                        // → register it for a scope-exit drop, unless it is persistent
                        // (owned elsewhere) — persistent skips auto-drop.
                        if (decl->lifetime != "persistent" && !ctx.cleanupStack.empty()) {
                            CompilerContext::ScopeDrop sd;
                            sd.addr = unwrappedAlloca;
                            sd.serNodes = ciIt->second.serNodesVar;
                            sd.serNodesCount = ciIt->second.serNodesCount;
                            sd.ownershipId =
                                (ctx.ownershipPlan != nullptr && ctx.ownershipPlan->declarations.count(decl) != 0)
                                ? ctx.ownershipPlan->declarations.at(decl) : NoOwnership;
                            sd.debugName = decl->varName; sd.debugType = decl->typeName;
                            ctx.cleanupStack.back().push_back(sd);
                        }
                    } else {
                        const uint64_t sz = ctx.module().getDataLayout().getTypeAllocSize(declTy);
                        llvm::Function* const mcf = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                        static_cast<void>(ctx.builder.CreateCall(mcf, {
                            unwrappedAlloca,
                            initRaw,
                            ctx.getSizeConst(sz)
                        }));
                        // sys.deserialize returns a fresh malloc'd carrier (__aiml_deser_T); the memcpy
                        // moved its bytes (inner heap pointers included) into the inline value-model slot,
                        // which now owns them and frees them at its scope-drop. Free the abandoned carrier
                        // shell here, else it leaks sizeof(T) per call (spec/61 §3/§6.1).
                        if (auto* const dc = llvm::dyn_cast<llvm::CallInst>(initRaw); dc != nullptr) {
                            if (auto* const cf = dc->getCalledFunction(); cf != nullptr) {
                                if (cf->getName().starts_with("__aiml_deser_")) {
                                    static_cast<void>(ctx.builder.CreateCall(
                                        ctx.getFunction("free", ctx.builder.getVoidTy(), {ptrTy}), {initRaw}));
                                }
                            }
                        }
                        // spec/61 §5.4/§7 CopyRetain (endphase-crash fix): value-model materialised from
                        // a sharing VIEW (is_view_alias) via a pointer/memcpy — retain its shareable field
                        // handles so this local holds its OWN refs; its scope-drop (registered above) then
                        // balances a later member-store's release-old (mana_choice double-free). Not a
                        // deserialize carrier (freed above; mutually exclusive with a view init).
                        Symbol* const _vsym_mc = resolveVariable(decl->varName);
                        if (_vsym_mc != nullptr && (_vsym_mc->is_view_alias || _vsym_mc->is_copy_retain)
                            && ciIt != ctx.classes.end()
                            && ciIt->second.hasHeapFields && ciIt->second.serNodesVar != nullptr) {
                            llvm::Function* const rf = ctx.getFunction("aiml_ser_retain", ctx.builder.getVoidTy(),
                                {ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                            static_cast<void>(ctx.builder.CreateCall(rf, { unwrappedAlloca, ciIt->second.serNodesVar,
                                ctx.builder.getInt32(ciIt->second.serNodesCount) }));
                        }
                    }
                    ctx.kvGetCopy = false;  // reset; only applies to this decl
                } else {
                    // ptr<T>/ref<T> = struct_var: store the address of the struct, not the
                    // struct value itself (which would overflow the 8-byte pointer alloca).
                    llvm::Value* const storeVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal));
                    const bool isPtrTarget = (decl->typeName.rfind("ptr<", 0) == 0 ||
                                        decl->typeName.rfind("ref<", 0) == 0)
                                       && decl->typeName.back() == '>';
                    if (isPtrTarget && storeVal != nullptr && storeVal->getType()->isStructTy()) {
                        // initVal is a loaded struct — we need the ADDRESS instead (a ptr/ref binds
                        // the lvalue). A plain variable → its alloca; an `at`/member view → the
                        // element/field address via emitLValueAddress (else the loaded struct value
                        // was written into the 8-byte ref slot → garbage pointer, crash on deref).
                        llvm::Value* addrVal = nullptr;
                        if (auto* const varExpr = dynamic_cast<VariableExpr*>(decl->initialValue.get()); varExpr != nullptr) {
                            Symbol* const srcSym = resolveVariable(varExpr->name);
                            if (srcSym != nullptr) { addrVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
                                srcSym->ir_alloca_inst != nullptr ? srcSym->ir_alloca_inst
                                                       : ctx.ir_gen->wrap(srcSym->alloca_inst))); }
                        }
                        if (addrVal == nullptr) {
                            std::string lvtn;
                            IRValue* const av = emitLValueAddress(decl->initialValue.get(), lvtn);
                            if (av != nullptr) { addrVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(av)); }
                        }
                        if (addrVal != nullptr) { initVal = ctx.ir_gen->wrap(addrVal); }
                    }
                    // Numeric coercion (int↔int, int→float, float→int)
                    llvm::Value* const sv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(initVal));
                    if (sv != nullptr) {
                        llvm::Type* const targetTy = ctx.getLLVMType(decl->typeName);
                        if (targetTy != nullptr && targetTy != sv->getType()) {
                            if (targetTy->isIntegerTy() && sv->getType()->isIntegerTy()) {
                                const uint32_t dstBits = targetTy->getIntegerBitWidth();
                                const uint32_t srcBits = sv->getType()->getIntegerBitWidth();
                                if (dstBits < srcBits) {
                                    initVal = ctx.ir_gen->wrap(ctx.builder.CreateTrunc(sv, targetTy, "trunc_narrow"));
                                }
                                else if (srcBits == 1) {
                                    initVal = ctx.ir_gen->wrap(ctx.builder.CreateZExt(sv, targetTy, "zext_bool"));
                                }
                                else {
                                    initVal = ctx.ir_gen->wrap(ctx.builder.CreateSExt(sv, targetTy, "sext_widen"));
                                }
                            } else if (targetTy->isFloatingPointTy() && sv->getType()->isIntegerTy()) {
                                initVal = ctx.ir_gen->wrap(ctx.builder.CreateSIToFP(sv, targetTy, "int_to_fp"));
                            } else if (targetTy->isIntegerTy() && sv->getType()->isFloatingPointTy()) {
                                initVal = ctx.ir_gen->wrap(coerceFloatToIntegral(ctx, sv, targetTy, decl->typeName));
                            } else if (targetTy->isFloatingPointTy() && sv->getType()->isFloatingPointTy()) {
                                if (llvm::Constant* const c = floatLiteralIn(decl->initialValue.get(), targetTy); c != nullptr) {
                                    initVal = ctx.ir_gen->wrap(static_cast<llvm::Value*>(c));
                                }   // spec/04_1 §7a
                                else {
                                    initVal = ctx.ir_gen->wrap(ctx.builder.CreateFPCast(sv, targetTy, "fp_cast"));
                                }
                            } else {
                                // No other case.
                            }
                        }
                    }
                    static_cast<void>(ctx.ir_gen->createStore(initVal, alloca));
                    // spec/61 §5.4/§7 CopyRetain (endphase-crash fix): value-model materialised from a
                    // sharing VIEW (is_view_alias) via a LOADED struct value (at on an inline value-model
                    // list element returns the struct, not a pointer — the memcpy branch is skipped).
                    // Retain its shareable field handles so this local holds its OWN refs; its scope-drop
                    // (registered above) balances a later member-store's release-old (mana_choice
                    // double-free). Lockstep with the memcpy-path retain + freshOwned.
                    Symbol* const _vsym_st = resolveVariable(decl->varName);
                    if (_vsym_st != nullptr && (_vsym_st->is_view_alias || _vsym_st->is_copy_retain)) {
                        auto vmi = ctx.classes.find(decl->typeName);
                        if (vmi != ctx.classes.end() && vmi->second.hasHeapFields && vmi->second.serNodesVar != nullptr) {
                            llvm::Type* const ptrTy2 = llvm::PointerType::get(ctx.context, 0);
                            llvm::Value* const aRaw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca));
                            llvm::Function* const rf = ctx.getFunction("aiml_ser_retain", ctx.builder.getVoidTy(),
                                {ptrTy2, ptrTy2, ctx.builder.getInt32Ty()});
                            static_cast<void>(ctx.builder.CreateCall(rf, { aRaw, vmi->second.serNodesVar,
                                ctx.builder.getInt32(vmi->second.serNodesCount) }));
                        }
                    }
                }
            }
        }
    }
    if (decl->initialValue && ctx.memV3 && ctx.lifetimeDropsEnabled && unwrappedAlloca != nullptr && !isPrePromotedGlobal) {
        emitResourceBindTransfer(decl->typeName, decl->initialValue.get(), unwrappedAlloca);
    }
    // AIML_TRACE_SYMBOL: log the symbol's value at declaration (birth of its lifetime).
    if (aimlTraceSymbol(decl->varName)) {
        auto sit = ctx.symbol_table.find(decl->varName);
        const int32_t kind = aimlTraceKind(ctx, decl->typeName);
        if (kind >= 0 && sit != ctx.symbol_table.end() && sit->second.ir_alloca_inst != nullptr) {
            llvm::Value* const a = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(sit->second.ir_alloca_inst));
            ctx.traceDeclarationSites[a] = ctx.fmtLoc();
            emitSymbolValueTrace(ctx, "DECL", decl->varName, kind, decl->typeName, a);
        }
    }
}
// Conservative assignment-compatibility guard.  Runs at the scalar
// createStore fallback — AFTER all legitimate coercions (int↔int, int↔float,
// string→int, enum←int, path-intern) and AFTER the container/model memcpy/
// deep-copy branches.  Catches silent garbage: a pointer/struct stored into a
// numeric/enum slot, or a number stored into a string.  ptr<>/ref<>/any/path/
// container targets are handled by other branches and skipped here.  Returns a
// human message on mismatch, "" when compatible.
static std::string scalarStoreMismatch(CompilerContext& ctx,
                                       const std::string& typeName,
                                       const llvm::Value* sv) {
    if (sv == nullptr || typeName.empty() || typeName == "any" || typeName == "path") { return ""; }
    if (typeName.rfind("ptr<", 0) == 0 || typeName.rfind("ref<", 0) == 0) { return ""; }
    if (typeName.rfind("list<", 0) == 0 || typeName.rfind("map<", 0) == 0 ||
        typeName.rfind("buffer<", 0) == 0) { return ""; }
    llvm::Type* const tgt = ctx.getLLVMType(typeName);
    if (tgt == nullptr) { return ""; }
    llvm::Type* const vt = sv->getType();
    const bool valPtr = vt->isPointerTy();
    const bool valAgg = vt->isStructTy() || vt->isArrayTy();
    const bool valNum = vt->isIntegerTy() || vt->isFloatingPointTy();
    if ((tgt->isIntegerTy() || tgt->isFloatingPointTy()) && (valPtr || valAgg)) {
        return "target is numeric/enum (" + typeName + ") but the value is a pointer/string/struct";
    }
    if (typeName == "string" && (valNum || valAgg)) {
        return "target is string but the value is numeric/struct";
    }
    return "";
}

// True if `derived` is `base` or transitively inherits from it (parentName chain).
static bool modelIsAncestor(CompilerContext& ctx, std::string derived, const std::string& base) {
    int32_t guard = 0;
    while (!derived.empty() && guard < 64) {
        ++guard;
        if (derived == base) { return true; }
        auto it = ctx.classes.find(derived);
        if (it == ctx.classes.end()) { break; }
        derived = it->second.parentName;
    }
    return false;
}
// Two models are assignment-related if one inherits from the other (either
// direction) — a derived value into a base slot copies the shared prefix.
static bool modelsInheritanceRelated(CompilerContext& ctx, const std::string& a, const std::string& b) {
    return modelIsAncestor(ctx, a, b) || modelIsAncestor(ctx, b, a);
}

// spec/61 §5.4: `.get`/`.at`/`.first`/`.last` on a container (list/map/cascade) or a Class-6 store
// (Kv/Store/TimeSeries/VecStore) yields a `ref<T>` BORROW — it never hands out a second owner. So
// binding the read to a `ptr<T>` (a UNIQUE OWNER) — by `decl` or by `set` — is illegal: the borrow
// would be treated as owned and freed on drop/reassign (the test_model / db-reopen double-free
// class). Scoped to KNOWN borrow-returning receivers so a user method named `get` is not caught.
// Returns true (and reports) when `value` is such a read.
bool Compiler::borrowReadInfo(Expr* value, std::string& meth, std::string& recv) {
    meth.clear(); recv.clear();
    if (auto* const ce = dynamic_cast<CallExpr*>(value); ce != nullptr) {
        const std::string& fn = ce->functionName;
        const size_t dp = fn.rfind('.');
        if (dp != std::string::npos) {
            std::string m = fn.substr(dp + 1);
            if (m == "get" || m == "at" || m == "first" || m == "last") { meth = m; recv = fn.substr(0, dp); }
        }
    } else if (auto* const ax = dynamic_cast<AtExpr*>(value); ax != nullptr) {
        // `{ at: [c, i] }` with NO trailing member path is exactly `c.at(i)` — a borrow read.
        // The container may be a MEMBER PATH (`det.items_inv`, `<.index`) just as in the CallExpr
        // branch above; the type resolution below handles dotted receivers (dottedPathType), so
        // restricting this to dot-free names silently exempted every `{at: [a.b, i]}` from the
        // §5.4/§6.2 checks while the equivalent `a.b.at(i)` spelling was rejected.
        if (ax->memberPath.empty()) {
            if (auto* const cv = dynamic_cast<VariableExpr*>(ax->container.get()); cv != nullptr)
                { meth = "at"; recv = cv->name; }
        }
    } else {
        // No other case.
    }
    bool ret_val{};
    if (meth.empty()) {
        ret_val = false;
    } else {
        std::string rt;
        if (recv == "yaml") { rt = "yaml"; }   // builtin namespace: yaml.get → node view (borrow)
        else if (recv == "json") { rt = "json"; }   // spec/76: json.get/item/value → node view (borrow)
        else if (Symbol* const rs = resolveVariable(recv); rs != nullptr) { rt = rs->typeName; }
        // A field path (`bag.notes.get`, `<.index.get`): the container is a member — the
        // read is just as much a borrow (the owning model/instance keeps the only reference).
        else if (recv.find('.') != std::string::npos) { rt = dottedPathType(recv); } else {
            // No other case.
        }
        // Scoped to KNOWN borrow-returning receivers so a user method happening to be named
        // `get` is not caught.
        const bool borrowSource = rt == "yaml" || rt == "json"
            || rt.rfind("list<", 0) == 0 || rt.rfind("map<", 0) == 0
            || rt.rfind("cascade<", 0) == 0 || rt.rfind("array<", 0) == 0
            || rt.rfind("Kv<", 0) == 0 || rt.rfind("Store<", 0) == 0
            || rt.rfind("TimeSeries<", 0) == 0 || rt == "VecStore";
        if (!borrowSource) {
            meth.clear(); recv.clear();
            ret_val = false;
        } else {
            ret_val = true;
        }
    }
    return ret_val;
}

// spec/61 §4.1: `x.field` where x is a struct the RUNTIME fills and owns (it is handed to the
// program by reference, a field is a borrow of the runtime's string).
bool Compiler::isRuntimeStructMemberRead(Expr* value) {
    static const std::set<std::string> kRuntimeStructs = {
        "StepRun", "rpc_event", "mirror_event", "zip_entry", "tar_entry", "VecResult",
    };
    auto* const ve = dynamic_cast<VariableExpr*>(value);
    bool ret_val{};
    if (ve == nullptr) {
        ret_val = false;
    } else {
        const size_t dot = ve->name.find('.');
        if (dot == std::string::npos || ve->name.find('.', dot + 1) != std::string::npos) {
            ret_val = false;
        } else {
            Symbol* const sym = resolveVariable(ve->name.substr(0, dot));
            if (sym == nullptr) {
                ret_val = false;
            } else {
                std::string tn = sym->typeName;
                for (const char* wrap : {"ref<", "ptr<"}) {
                    if (tn.rfind(wrap, 0) == 0 && tn.back() == '>') { tn = tn.substr(aiml::rt::str_length(wrap), tn.size() - aiml::rt::str_length(wrap) - 1); }
                }
                ret_val = kRuntimeStructs.count(tn) > 0;
            }
        }
    }
    return ret_val;
}

bool Compiler::isContainerBorrowRead(Expr* value) {
    std::string meth;
    std::string recv;
    return borrowReadInfo(value, meth, recv);
}

bool Compiler::rejectPtrBindOfBorrow(Expr* value, const std::string& varName, const std::string& ptrType,
                                     const YAML::Node& where) {
    std::string meth;
    std::string recv;
    if (!borrowReadInfo(value, meth, recv)) { return false; }
    std::string inner = ptrType.substr(4, ptrType.size() - 5);
    LOG_ERROR(ctx.fmtLoc(where) + "'" + varName + "' binds a "
        "'" + meth + "' read to ptr<" + inner + ">, but '" + meth + "' yields a "
        "ref<" + inner + "> BORROW (the container/store keeps ownership; it never "
        "hands out a second owner). A ptr<T> is a UNIQUE OWNER, so this would free a "
        "box it does not own (double-free on drop/reassign). Declare it 'ref<" + inner +
        ">' to borrow, or use '" + recv + ".get_copy(…)' for an independent owned "
        "copy (§5.4).");
    return true;
}

// spec/61 §5: `set: [local, other_local]` on memV3 container handles shares (incref), never moves.
static bool setTargetSharesLocalHandle(SetStmt* setStmt) {
    const std::string& t = setStmt->target;
    return t.find('.') == std::string::npos && t.find('<') == std::string::npos
        && t.find('-') == std::string::npos;
}

void Compiler::visitSetStmt(SetStmt* setStmt) {
    // spec/71 §1.3: `set: [p, { at: [vals, i] }]` with p a ref<M>/ptr<M> binds the element address.
    if (setStmt->value && (dynamic_cast<AtExpr*>(setStmt->value.get())) != nullptr) {
        std::string tg = setStmt->target.rfind("<.", 0) == 0 ? "this." + setStmt->target.substr(2) : setStmt->target;
        std::string tt;
        if (tg.find('.') == std::string::npos) { if (Symbol* const ts = resolveVariable(tg); ts != nullptr) { tt = ts->typeName; } }
        else { tt = dottedPathType(tg); }
        ctx.atAddressWanted = (tt.rfind("ptr<", 0) == 0 || tt.rfind("ref<", 0) == 0);
    }
    struct AtAddressReset { CompilerContext& c; ~AtAddressReset() { c.atAddressWanted = false; } } atAddressReset{ctx};
    // spec/71 §2/§5: the queries are read-only properties — except `.capacity` of a list, map,
    // hashmap or Kv, which `set:` changes (F71-1; refused below len → F71-3).
    {
        const std::string& tg = setStmt->target;
        const size_t dp = tg.rfind('.');
        std::string q = dp == std::string::npos ? "" : tg.substr(dp + 1);
        if (aiml::vocab::isQueryName(q)) {
            std::string base = tg.substr(0, dp);
            std::string bn = base.rfind("<.", 0) == 0 ? "this." + base.substr(2) : base;
            std::string bt;
            if (bn.find('.') == std::string::npos) { if (Symbol* const s = resolveVariable(bn); s != nullptr) { bt = s->typeName; } }
            else { bt = dottedPathType(bn); }
            if ((bt.rfind("ptr<", 0) == 0 || bt.rfind("ref<", 0) == 0) && bt.back() == '>') { bt = bt.substr(4, bt.size() - 5); }
            if (aiml::vocab::hasQueryProperties(bt)) {
                const bool settable = q == "capacity" && (aiml::vocab::isList(bt) || aiml::vocab::isMap(bt) ||
                                                   aiml::vocab::isHashmap(bt) || aiml::vocab::isKv(bt));
                if (!settable) {
                    LOG_ERROR(ctx.fmtLoc(setStmt->sourceNode) + "`" + tg + "` is read-only: " +
                              (q == "capacity" ? "the capacity of a " + bt + " cannot be set (spec/71 §5)"
                                               : "." + q + " is a query (spec/71 §2)"));
                    return;
                }
                IRValue* const nv = setStmt->value ? visitExpression(setStmt->value.get()) : nullptr;
                VariableExpr lenExpr(base + ".len");
                lenExpr.sourceNode = setStmt->sourceNode;
                IRValue* const lv = visitExpression(&lenExpr);
                VariableExpr baseExpr(base);
                std::string lt;
                IRValue* const addr = emitLValueAddress(&baseExpr, lt);
                if (nv == nullptr || lv == nullptr || addr == nullptr) {
                    LOG_ERROR(ctx.fmtLoc(setStmt->sourceNode) + "cannot set `" + tg + "`");
                    return;
                }
                llvm::Value* c = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(addr));
                if (aiml::vocab::isHashmap(bt) || aiml::vocab::isKv(bt)) {
                    c = ctx.builder.CreateLoad(llvm::PointerType::get(ctx.context, 0), c, "cap_set_h");
                }
                ListImpl::setCapacity(ctx, c, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(nv)),
                                      static_cast<llvm::Value*>(ctx.ir_gen->unwrap(lv)));
                return;
            }
        }
    }
    // spec/10: `set: [target, [v1, v2, ...]]` REPLACES the contents — a `clear`, then a `push`
    // per element.  Deliberately via the ordinary method dispatch (`target.clear`/`target.push`),
    // so that members, memV3 handles, string ownership and number conversion are treated exactly
    // as with a hand-written `call: [target.push, v]` — no second path that can drift.
    if (auto* const listLit = dynamic_cast<BufferLiteralExpr*>(setStmt->value.get()); listLit != nullptr) {
        CallExpr clearCall(setStmt->target + ".clear");
        clearCall.sourceNode = setStmt->sourceNode;
        static_cast<void>(visitExpression(&clearCall));
        for (auto& elem : listLit->elements) {
            if (!elem) { continue; }
            CallExpr pushCall(setStmt->target + ".push");
            pushCall.sourceNode = setStmt->sourceNode;
            pushCall.args.push_back(std::move(elem));   // geliehen …
            static_cast<void>(visitExpression(&pushCall));
            elem = std::move(pushCall.args[0]);         // … and back into the AST
        }
        return;
    }
    // spec/02: a container target takes no scalar.  Before, the scalar landed in the
    // container slot and made it unusable (garbage in `.len`, then SIGSEGV).
    // Only UNAMBIGUOUS cases are rejected — a literal or a variable with a
    // known scalar type.  Calls and interpolations stay untouched, so that the
    // check forbids nothing that is correct.
    if (setStmt->value) {
        auto isContainer = [](const std::string& t) {
            return t.rfind("list<", 0) == 0 || t.rfind("map<", 0) == 0
                || t.rfind("buffer<", 0) == 0 || t.rfind("cascade<", 0) == 0
                || HashmapImpl::isHashmapType(t);
        };
        std::string tgt = setStmt->target;
        if (tgt.rfind("<.", 0) == 0) { tgt = "this." + tgt.substr(2); }
        std::string tt;
        if (tgt.find('.') == std::string::npos) {
            if (Symbol* const ts = resolveVariable(tgt); ts != nullptr) { tt = ts->typeName; }
        } else {
            tt = dottedPathType(tgt);
        }
        if (isContainer(tt)) {
            std::string vt;
            std::string shown;
            if (auto* const le = dynamic_cast<LiteralExpr*>(setStmt->value.get()); le != nullptr) {
                vt = le->type;
                // A bare number literal carries no type here yet ("unknown") —
                // then the written value is the more helpful information.
                shown = (vt.empty() || vt == "unknown") ? ("the literal " + le->value) : vt;
            } else if ((dynamic_cast<VariableExpr*>(setStmt->value.get())) != nullptr) {
                vt = declaredTypeOfExpr(setStmt->value.get());
                shown = vt;
            } else {
                // No other case.
            }
            if (!vt.empty() && !isContainer(vt)) {
                LOG_ERROR(ctx.fmtLoc() + "set: '" + setStmt->target + "' is " + tt
                          + ", the value is " + shown + " — a container takes no scalar."
                          + " For ONE element: call: [" + setStmt->target + ".push, <value>];"
                          + " for an index: idx: [" + setStmt->target + ", <index>, <value>];"
                          + " for the whole contents: set: [" + setStmt->target
                          + ", [v1, v2, ...]] (spec/02, spec/10).");
                return;
            }
        }
    }
    // spec/61 §5.4: a ptr<T> local must not be (re)bound to a container/store borrow read either.
    if (ctx.memV3 && setStmt->value && setStmt->target.find('.') == std::string::npos
        && setStmt->target.find('<') == std::string::npos) {
        if (Symbol* const ts = resolveVariable(setStmt->target); ts != nullptr) {
            const bool ptrTarget = ts->typeName.rfind("ptr<", 0) == 0 && ts->typeName.back() == '>';
            if (ptrTarget ? rejectPtrBindOfBorrow(setStmt->value.get(), setStmt->target, ts->typeName, setStmt->sourceNode) : false) {
                return;
            }
        }
    }
    // spec/61 §5.5/§7: the ownership plan decides whether a local rebind releases the old value.
    const char* rebindCopyFn = "aiml_ser_deep_copy";
    if (ctx.ownershipPlan != nullptr) {
        auto pit = ctx.ownershipPlan->statements.find(setStmt);
        if (pit != ctx.ownershipPlan->statements.end() && pit->second.rebindReleaseOld) {
            rebindCopyFn = "aiml_ser_deep_copy_replace";
        }
    }
    // spec/61 §5.5: a GLOBAL heap value model always owns its value (not tracked by the local
    // ownership plan) → a rebind releases the old heap too.
    if (setStmt->target.find('.') == std::string::npos && setStmt->target.find('<') == std::string::npos) {
        if (Symbol* const gs = resolveVariable(setStmt->target); gs != nullptr) {
            if (gs->is_global && gs->lifetime != "persistent" && ctx.isOwnedValueReturn(gs->typeName)) {
                rebindCopyFn = "aiml_ser_deep_copy_replace";
            }
        }
    }
    // Reset any leaked kv-dispatch flags from prior statements before evaluating
    // the rhs. visitCall on a `kv.get_copy(...)` inside the rhs will re-set
    // ctx.kvGetCopy = true, which the struct-assignment branch below honors
    // to emit aiml_ser_deep_copy instead of a shallow memcpy
    // (see doc/issue/kv_get_mutate_set_same_key_crash.md — same logic as
    // visitDeclStmt). Without this, `set: [exp, { call: [kv.get_copy, key] }]`
    // would leave exp and the kv decoded_cache sharing heap pointers, and the
    // first push+set-same-key after that crashes.
    ctx.kvGetCalled = false;
    ctx.kvGetCopy = false;
    ctx.kvGetValueType.clear();

    if (ctx.memV3 && ctx.lifetimeDropsEnabled && setStmt->value && setStmt->target.find('.') == std::string::npos
        && setStmt->target.find('<') == std::string::npos) {
        Symbol* const rs = resolveVariable(setStmt->target);
        if (rs != nullptr && !rs->is_byref_arg && (rs->typeName == "thread_handle" || rs->typeName == "process"
                   || HashmapImpl::isHashmapType(rs->typeName)
                   || (rs->typeName.rfind("chan<", 0) == 0 && rs->typeName.back() == '>'))) {
            llvm::Value* const slot = rs->ir_alloca_inst != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(rs->ir_alloca_inst))
                                                   : static_cast<llvm::Value*>(rs->alloca_inst);
            IRValue* const v = visitExpression(setStmt->value.get());
            const bool stored = (v != nullptr)
                ? emitResourceStore(rs->typeName, setStmt->value.get(), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v)), slot)
                : false;
            if (stored) {
                return;
            }
        }
    }
    // spec/61 §5.5/§6.1: rebinding an OWNED ptr<T> box local to a fresh box (`{new: T}` or an owning
    // call) secures the new box, then releases the old one (fields + shell), then stores.
    if (ctx.memV3 && ctx.lifetimeDropsEnabled && setStmt->target.find('.') == std::string::npos
        && setStmt->target.find('<') == std::string::npos) {
        Symbol* const bs = resolveVariable(setStmt->target);
        llvm::Value* const bslot = (bs != nullptr && bs->ir_alloca_inst != nullptr) ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(bs->ir_alloca_inst)) : nullptr;
        const CompilerContext::ScopeDrop* boxDrop = nullptr;
        if (bslot != nullptr && bs->typeName.rfind("ptr<", 0) == 0) {
            for (auto& fr : ctx.cleanupStack) { for (auto& d : fr) { if (d.addr == bslot && d.kind == 4) { boxDrop = &d; } } }
        }
        bool freshBox = dynamic_cast<NewExpr*>(setStmt->value.get()) != nullptr;
        if (auto* const fc = dynamic_cast<CallExpr*>(setStmt->value.get()); fc != nullptr) {
            const size_t dp = fc->functionName.rfind('.');
            std::string sn = (dp == std::string::npos) ? fc->functionName : fc->functionName.substr(dp + 1);
            freshBox = ctx.ownsReturnMatches(sn, bs != nullptr ? bs->typeName : "");
        }
        // spec/78: rebinding an owned union box — secure the new box, then release the old one
        // via its tag-dispatch drop (kind 25, null-safe), then store.  deserializeTargetType must
        // name the union so visitNewExpr boxes the fresh variant.
        if (bslot != nullptr && bs != nullptr && freshBox) {
            std::string inner = bs->typeName;
            if ((inner.rfind("ptr<", 0) == 0 || inner.rfind("ref<", 0) == 0) && !inner.empty() && inner.back() == '>') {
                inner = inner.substr(4, inner.size() - 5);
            } else if (inner.rfind("shared<", 0) == 0 && inner.back() == '>') {
                inner = inner.substr(7, inner.size() - 8);
            } else {
                // No other case.
            }
            if (ctx.isUnionType(inner)) {
                const CompilerContext::ScopeDrop* unionDrop = nullptr;
                for (auto& fr : ctx.cleanupStack) { for (auto& d : fr) { if (d.addr == bslot && d.kind == 25) { unionDrop = &d; } } }
                std::string savedDTT = ctx.deserializeTargetType;
                ctx.deserializeTargetType = bs->typeName;
                IRValue* const nv = visitExpression(setStmt->value.get());
                ctx.deserializeTargetType = savedDTT;
                llvm::Value* const newP = nv != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(nv)) : nullptr;
                if (newP != nullptr && newP->getType()->isPointerTy()) {
                    if (unionDrop != nullptr) { emitScopeDrop(ctx, *unionDrop); }   // frees old box, nulls slot
                    static_cast<void>(ctx.builder.CreateStore(newP, bslot));
                    return;
                }
            }
        }
        if (boxDrop != nullptr && freshBox) {
            llvm::Value* const bnodes = boxDrop->serNodes; const int32_t bnc = boxDrop->serNodesCount;
            IRValue* const nv = visitExpression(setStmt->value.get());
            llvm::Value* const newP = nv != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(nv)) : nullptr;
            if (newP != nullptr && newP->getType()->isPointerTy()) {
                llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                llvm::Value* const oldP = ctx.builder.CreateLoad(i8p, bslot, "box_old");
                llvm::Function* const fn = ctx.builder.GetInsertBlock()->getParent();
                llvm::BasicBlock* const relBB = llvm::BasicBlock::Create(ctx.context, "box_rel_old", fn);
                llvm::BasicBlock* const doneBB = llvm::BasicBlock::Create(ctx.context, "box_rel_done", fn);
                llvm::Value* const doRel = ctx.builder.CreateAnd(ctx.builder.CreateIsNotNull(oldP),
                                                           ctx.builder.CreateICmpNE(oldP, newP));
                static_cast<void>(ctx.builder.CreateCondBr(doRel, relBB, doneBB));
                ctx.builder.SetInsertPoint(relBB);
                if (bnodes != nullptr) { static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                                {i8p, i8p, ctx.builder.getInt32Ty()}), { oldP, bnodes, ctx.builder.getInt32(bnc) })); }
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p}), { oldP }));
                static_cast<void>(ctx.builder.CreateBr(doneBB));
                ctx.builder.SetInsertPoint(doneBB);
                static_cast<void>(ctx.builder.CreateStore(newP, bslot));
                return;
            }
        }
    }

    // spec/61 (A3): move-detection (consumeLocalDrop) is applied LATER — only after the
    // target and RHS are classified, so a local→local copy does not wrongly drop the source
    // (see §4.2/§4.4 below).  It must not run unconditionally here.

    std::string targetStr = setStmt->target;
    if (targetStr.find("<.") == 0) {
        targetStr = "this." + targetStr.substr(2);
    }

    // Support dot-notation (obj.prop) and dash-notation (arr-index)
    const size_t dotPos = targetStr.find('.');
    const size_t dashPos = targetStr.find('-');
    const size_t sepPos = (dotPos != std::string::npos) ? dotPos : dashPos;
    const bool isDash = (dashPos != std::string::npos && dotPos == std::string::npos);
    // spec/01: the deprecated hyphen index write (`set: [x-0, v]`) is removed. Direct to idx:.
    if (isDash) {
        LOG_ERROR(ctx.fmtLoc() + "deprecated hyphen index write '" + targetStr +
            "' is removed — use idx: [" + targetStr.substr(0, dashPos) +
            ", <index>, <value>] instead (spec/01).");
        return;
    }

    std::string baseName = (sepPos != std::string::npos) ? targetStr.substr(0, sepPos) : targetStr;
    std::string propName = (sepPos != std::string::npos) ? targetStr.substr(sepPos + 1) : "";

    // spec/61 §7.1 borrow-escape (ERROR — Migration A): storing a borrowed ptr/ref PARAMETER into
    // one of THIS object's OWNING members lets the pointee (owned by the caller) be reached after the
    // call returns, when it may already be gone — spec/61 §5.1/§6.2: "a borrow must not … store it".
    // Under the scope-default `new`-box auto-release this is a genuine double-free/UAF hazard, so it
    // is rejected. Fixes: declare the member ref<T> (weak back-edge, §6.2), copy the pointee, or take
    // ownership with a { lifetime: consumed } parameter. A `consumed` param is a MOVE-IN (the caller
    // gives up ownership), NOT a borrow → exempt it.
    if (!isDash && baseName == "this" && !propName.empty() && setStmt->value) {
        if (auto* const ve = dynamic_cast<VariableExpr*>(setStmt->value.get()); ve != nullptr) {
            auto vit = ctx.symbol_table.find(ve->name);
            if (vit != ctx.symbol_table.end() && vit->second.is_param
                && vit->second.lifetime != "consumed"
                && (vit->second.typeName.rfind("ptr<", 0) == 0
                    || vit->second.typeName.rfind("ref<", 0) == 0)) {
                // spec/61 §5.2/§6.2: a `ref<T>` MEMBER is a declared WEAK back-reference — it does not
                // own, does not incref, and is not freed through, so storing a borrow into it is the
                // sanctioned back-edge pattern (`Card { owner: ref<Zone> }`), NOT an escape. Only an
                // OWNING target member (bare model / ptr<T> / shared<T>) can dangle a borrowed pointee.
                // Look up the direct member's declared type; skip the warning for a ref<T> member.
                bool targetIsWeakRef = false;
                if (propName.find('.') == std::string::npos) {
                    auto cit = ctx.classes.find(ctx.currentClassKey());
                    if (cit != ctx.classes.end()) {
                        auto mit = cit->second.members.find(propName);
                        if (mit != cit->second.members.end()
                            && mit->second.typeName.rfind("ref<", 0) == 0) {
                            targetIsWeakRef = true;
                        }
                    }
                }
                if (!targetIsWeakRef) {
                    LOG_ERROR(ctx.fmtLoc() + "borrow-escape: storing borrowed parameter '" + ve->name +
                        "' (" + vit->second.typeName + ") into OWNING member '<." + propName + "'. Its "
                        "pointee is owned by the caller and may not outlive this object (spec/61 §6.2). "
                        "Declare the member ref<T> (weak back-edge), copy it, or take ownership with a "
                        "{ lifetime: consumed } parameter.");
                    return;
                }
            }
        }
    }

    Symbol* const sym = resolveVariable(baseName);
    if (sym == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "Undefined variable (set target): " + targetStr);
        return;
    }

    // spec/49 §21: `set [X, F(..., X, ...)]` — a heap value model passed by value and reassigned
    // from the call's result is a hard error (use ref<T> + in-place mutation).
    if (propName.empty() && !isDash) {
        if (auto* const rc = dynamic_cast<CallExpr*>(setStmt->value.get()); rc != nullptr) {
            auto tci = ctx.classes.find(sym->typeName);
            const bool heapValueModel = tci != ctx.classes.end() && tci->second.hasHeapFields
                && tci->second.serNodesVar != nullptr && !tci->second.isBuiltin && !ctx.isRefcountModel(sym->typeName);
            if (heapValueModel) {
                for (const auto& a : rc->args) {
                    auto* const av = dynamic_cast<VariableExpr*>(a.get());
                    if (av != nullptr && av->name == baseName) {
                        LOG_ERROR(ctx.fmtLoc(setStmt->sourceNode) + "'" + baseName + "' (" + sym->typeName +
                            ") is passed by value to '" + rc->functionName + "' and reassigned from its result"
                            " — pass ref<" + sym->typeName + "> and mutate in place (spec/49 §21)");
                        return;
                    }
                }
            }
        }
    }

    // spec/61 §5.4/§7 (memV3): a VALUE-COPY into a whole MOVE-ONLY value Model duplicates a unique
    // owner (ptr<T>/tensor) → double-free/dangling. The concrete crash was `set: [<.inner, an_inner]`
    // copying a tensor-bearing model per-field (dropped the tensor / would double-free). Reject the
    // value-copy form (plain value-model variable → bare value-model target). Legal alternatives: a
    // ref<Model> target (borrow/alias) or `{ clone: … }` (independent copy). Precise + low-risk: only
    // a bare value-model source variable into a bare value-model move-only target is caught here.
    if (ctx.memV3 && setStmt->value) {
        std::string tgtModelTy;
        if (propName.empty()) { tgtModelTy = sym->typeName; }
        else if (propName.find('.') == std::string::npos) {
            std::string bcls = sym->typeName;
            if (bcls.rfind("ptr<", 0) == 0 || bcls.rfind("ref<", 0) == 0 || bcls.rfind("shared<", 0) == 0) {
                const size_t lt = bcls.find('<');
                if (lt != std::string::npos && bcls.back() == '>') { bcls = bcls.substr(lt + 1, bcls.size() - lt - 2); }
            }
            auto bci = ctx.classes.find(bcls);
            if (bci != ctx.classes.end()) {
                auto mit = bci->second.members.find(propName);
                if (mit != bci->second.members.end()) { tgtModelTy = mit->second.typeName; }
            }
        } else {
            // No other case.
        }
        if (!tgtModelTy.empty()
            && tgtModelTy.rfind("ptr<", 0) != 0 && tgtModelTy.rfind("ref<", 0) != 0
            && tgtModelTy.rfind("shared<", 0) != 0
            && ctx.classes.count(tgtModelTy) != 0 && !ctx.classes[tgtModelTy].isBuiltin
            && modelIsMoveOnly(ctx, tgtModelTy)) {
            if (auto* const ve = dynamic_cast<VariableExpr*>(setStmt->value.get()); ve != nullptr) {
                if (ve->name.find('.') == std::string::npos) {
                    Symbol* const ssym = resolveVariable(ve->name);
                    if (ssym != nullptr) {
                        const std::string& st = ssym->typeName;
                        const bool srcIsValueModel = st.rfind("ptr<", 0) != 0 && st.rfind("ref<", 0) != 0
                            && st.rfind("shared<", 0) != 0 && ctx.classes.count(st) != 0;
                        if (srcIsValueModel) {
                            LOG_ERROR(ctx.fmtLoc() + "set: value-copies MOVE-ONLY model '" + tgtModelTy +
                                "' from '" + ve->name + "' (it owns a ptr<T>/tensor, §7) — duplicating a "
                                "unique owner (double-free/dangling). Declare the target 'ref<" + tgtModelTy +
                                ">' to alias/borrow, or assign '{ clone: " + ve->name + " }' for an "
                                "independent copy (§5.4/§7).");
                            return;
                        }
                    }
                }
            }
        }
    }

    IRValue* const baseAlloca = sym->ir_alloca_inst != nullptr ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst);
    IRType* const baseElemTy = sym->ir_element_type != nullptr ? sym->ir_element_type : ctx.ir_gen->wrapType(sym->element_type);
    
    if (baseAlloca == nullptr) { return; }

    // ── spec/61 §4.2/§4.4/§4.6: ownership-correct assignment for a PLAIN-LOCAL target ──
    // The move-detection (consumeLocalDrop) that used to run unconditionally at the top is
    // decided here, after target + RHS are known:
    //   • self-assignment (set:[x,x]) is a no-op — never lose the single owner's drop, never
    //     free-then-read the same heap (§4.6);
    //   • a local→local copy of a heap-bearing model is a DEEP copy so source and target stay
    //     independently owned (both keep their scope-drop) — a shallow struct copy plus
    //     consuming the source would dangle the source when the target is dropped (§4.2);
    //   • every other case falls through to consumeLocalDrop (the move into a member/container/
    //     return sink, unchanged).
    if (propName.empty() && !isDash) {
        if (auto* const sv = dynamic_cast<VariableExpr*>(setStmt->value.get()); sv != nullptr) {
            if (sv->name == baseName) { return; }   // §4.6 self-assignment: no-op
            if (ctx.lifetimeDropsEnabled     // AIML_LIFETIME_DROPS=0 → full pre-feature revert
                && sv->name.find('.') == std::string::npos && sv->name.find('<') == std::string::npos
                && !sym->is_global) {
                auto tci = ctx.classes.find(sym->typeName);
                Symbol* const ssym = resolveVariable(sv->name);
                // AIML v2: a refcount-model local holds a %M* (pointer), NOT an inline struct — this
                // local→local DEEP-COPY (which passes both ALLOCAS to aiml_ser_deep_copy) would read
                // the %M* slot as a struct base → crash (lifetime lab 08). Skip it so the v2 rebind
                // branch below (incref-new / decref-old / store the %M*) handles it by reference.
                if (tci != ctx.classes.end() && tci->second.hasHeapFields && tci->second.serNodesVar != nullptr
                    && !ctx.isRefcountModel(sym->typeName)
                    && ssym != nullptr && ssym->typeName == sym->typeName && !ssym->is_global
                    && ssym->ir_alloca_inst != nullptr) {
                    // Finding #7: this early deep-copy path returns before the generic const
                    // check below, so enforce it here — a const target must not be written.
                    if (sym->is_const) {
                        LOG_ERROR(ctx.fmtLoc() + "Cannot assign to const variable " + targetStr);
                        return;
                    }
                    // §4.4.5: an owned target releases its old heap (rebindCopyFn = _replace).
                    llvm::Value* const dst = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                    llvm::Value* const src = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(ssym->ir_alloca_inst));
                    llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
                    llvm::Function* const dc = ctx.getFunction(rebindCopyFn,
                        ctx.builder.getVoidTy(), {p, p, p, ctx.builder.getInt32Ty()});
                    static_cast<void>(ctx.builder.CreateCall(dc, { dst, src, tci->second.serNodesVar,
                                                 ctx.builder.getInt32(tci->second.serNodesCount) }));
                    return;   // source keeps its drop — do NOT consumeLocalDrop
                }
            }
        }
        // spec/61 §4.2/§5.4: `set: [out, {at:[list<Model>, i]}]` — a value-model VIEW assigned to an
        // owned value-model local must DEEP-COPY. `at` yields a shallow struct whose container/string
        // field pointers ALIAS the container element's buffers; a plain struct store makes `out` share
        // them, and when `out` is later dropped or returned (producer) it frees buffers the container
        // still owns → multi-free (load_entry_at's `set out=at(lez,pos)` then `return out`, freed once
        // per damage_zone loop iteration → test_creature_damage). The VariableExpr case above covers
        // `set:[out, othervar]`; this covers a view-shaped RHS. Spill the loaded view struct and
        // deep-copy through it, so `out` gets an INDEPENDENT heap; the container keeps its ownership.
        if (ctx.lifetimeDropsEnabled && !sym->is_global
            && (dynamic_cast<AtExpr*>(setStmt->value.get())) != nullptr) {
            auto tci = ctx.classes.find(sym->typeName);
            if (tci != ctx.classes.end() && tci->second.hasHeapFields && tci->second.serNodesVar != nullptr
                && tci->second.type != nullptr && !ctx.isRefcountModel(sym->typeName)) {
                if (sym->is_const) {
                    LOG_ERROR(ctx.fmtLoc() + "Cannot assign to const variable " + targetStr);
                    return;
                }
                IRValue* const rv = visitExpression(setStmt->value.get());
                llvm::Value* const rval = rv != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(rv)) : nullptr;
                if (rval != nullptr) {
                    llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
                    llvm::Value* srcAddr = nullptr;
                    if (rval->getType()->isPointerTy()) {
                        srcAddr = rval;                       // `at` already gave the element pointer
                    } else {
                        llvm::Type* const mt = tci->second.type;
                        llvm::AllocaInst* const tmp = ctx.createEntryAlloca(mt, "setview_src");
                        static_cast<void>(ctx.builder.CreateStore(rval, tmp)); // spill the shallow view struct
                        srcAddr = tmp;
                    }
                    llvm::Value* const dst = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                    llvm::Function* const dc = ctx.getFunction(rebindCopyFn,
                        ctx.builder.getVoidTy(), {p, p, p, ctx.builder.getInt32Ty()});
                    static_cast<void>(ctx.builder.CreateCall(dc, { dst, srcAddr, tci->second.serNodesVar,
                                                 ctx.builder.getInt32(tci->second.serNodesCount) }));
                    return;   // source (container) keeps its ownership — do NOT consumeLocalDrop
                }
            }
        }
    }
    // spec/61 §7.0 (Increment C): does the ownership plan classify this MEMBER store as a
    // DeepCopy (source is a param/view/rebound local, not an owned local)? If so the member
    // must get an INDEPENDENT heap and the source is NOT consumed (it keeps its ownership).
    bool memberDeepCopy = false;
    if (ctx.ownershipPlan != nullptr && ctx.lifetimeDropsEnabled) {   // AIML_LIFETIME_DROPS=0 → full pre-feature revert
        auto sp = ctx.ownershipPlan->statements.find(setStmt);
        if (sp != ctx.ownershipPlan->statements.end()
            && sp->second.transfer == AIML::AST::Transfer::DeepCopy) {
            memberDeepCopy = true;
        }
    }
    // Move (default): a plain owned local moved into a longer-lived sink → drop its cleanup.
    // Skipped for a planned DeepCopy (the source is copied, so it retains its own drop).
    // spec/61 §7: a MANAGED string local SOURCE in a `set` is COPIED into the target (plain-local
    // target → assign_copy dup; member target → incref below), never moved via this path — and this
    // consume runs BEFORE the value is loaded (nulling here would feed null to the store). So skip it
    // for a managed string source; the source keeps its owned ref + null-safe drop.
    bool srcIsManagedString = false;
    Symbol* memberHandleSource = nullptr;
    if (auto* const sv = dynamic_cast<VariableExpr*>(setStmt->value.get()); sv != nullptr) {
        if (sv->name.find('.') == std::string::npos && sv->name.find('<') == std::string::npos) {
            auto sit = ctx.symbol_table.find(sv->name);
            if (sit != ctx.symbol_table.end() && isManagedStringLocalSym(sit->second)) {
                srcIsManagedString = true;
            }
            if (ctx.memV3 && !propName.empty() && sit != ctx.symbol_table.end()
                && ctx.isMemV3ContainerHandle(sit->second.typeName)) {
                memberHandleSource = &sit->second;
            }
        }
    }
    // spec/61 §8/§5.4 (F3): re-binding a `ref<T>` borrow (`set: [view, owner]`) must NOT transfer
    // ownership — the source stays a valid owner and keeps its drop. So the plain-local ref target
    // does not consume the source. (The store below aliases the owner's pointer into the ref slot.)
    bool targetIsRefBorrow = ctx.memV3 && propName.empty() && !isDash
        && sym->typeName.rfind("ref<", 0) == 0;
    // spec/61 §6.2: the same for a `ref<T>` MEMBER field (`set: [card.owner, {ref: zone}]`, lowered to
    // bare `zone`): a weak back-edge is a borrow, so the source owner keeps its drop (probe 08). The
    // field is a raw pointer store below; do NOT consume the source.
    if (ctx.memV3 && !targetIsRefBorrow && !propName.empty() && !isDash
        && propName.find('.') == std::string::npos) {
        std::string bcls = sym->typeName;
        if (bcls.rfind("ptr<", 0) == 0 || bcls.rfind("shared<", 0) == 0 || bcls.rfind("ref<", 0) == 0) {
            const size_t lt = bcls.find('<');
            if (lt != std::string::npos && bcls.back() == '>') { bcls = bcls.substr(lt + 1, bcls.size() - lt - 2); }
        }
        auto bci = ctx.classes.find(bcls);
        if (bci != ctx.classes.end()) {
            auto mit = bci->second.members.find(propName);
            if (mit != bci->second.members.end() && mit->second.typeName.rfind("ref<", 0) == 0) {
                targetIsRefBorrow = true;
            }
        }
    }
    // spec/61 §6.2/§5.5: a shared<T> (refcount) target SHARES a variable source (incref below) — the
    // source keeps its own reference and drop, so it must not be consumed as a move.
    bool targetIsRcShare = false;
    if ((dynamic_cast<VariableExpr*>(setStmt->value.get())) != nullptr) {
        if (propName.empty()) { targetIsRcShare = ctx.isRefcountModel(sym->typeName); }
        else if (propName.find('.') == std::string::npos) {
            std::string bcls = sym->typeName;
            if (bcls.rfind("ptr<", 0) == 0 || bcls.rfind("shared<", 0) == 0 || bcls.rfind("ref<", 0) == 0) {
                const size_t lt = bcls.find('<');
                if (lt != std::string::npos && bcls.back() == '>') { bcls = bcls.substr(lt + 1, bcls.size() - lt - 2); }
            }
            auto bci = ctx.classes.find(bcls);
            if (bci != ctx.classes.end()) {
                auto mit = bci->second.members.find(propName);
                if (mit != bci->second.members.end()) { targetIsRcShare = ctx.isRefcountModel(mit->second.typeName); }
            }
        } else {
            // No other case.
        }
    }
    // spec/61 §8: a container param/global source is shared (incref in the handle-set path), never moved.
    // §5: so is a plain local source rebound into a plain local (`set: [a, b]`) — b keeps its drop.
    bool srcIsSharedHandle = false;
    if (auto* const sv = dynamic_cast<VariableExpr*>(setStmt->value.get()); sv != nullptr) {
        if (sv->name.find('.') == std::string::npos && sv->name.find('<') == std::string::npos) {
            if (Symbol* const ss = resolveVariable(sv->name); ss != nullptr) {
                srcIsSharedHandle = (ss->is_param || ss->is_global || setTargetSharesLocalHandle(setStmt))
                    && ctx.isMemV3ContainerHandle(ss->typeName);
            }
        }
    }
    // spec/61 Class 5/4: a chan source is shared (retain), a thread_handle source is nulled at runtime
    // (emitResourceStore) — both keep their null-safe drop.
    bool srcIsResource = false;
    if (ctx.memV3 && ctx.lifetimeDropsEnabled) {
        if (auto* const sv = dynamic_cast<VariableExpr*>(setStmt->value.get()); sv != nullptr) {
            if (sv->name.find('.') == std::string::npos && sv->name.find('<') == std::string::npos) {
                if (Symbol* const ss = resolveVariable(sv->name); ss != nullptr) {
                    srcIsResource = ss->typeName == "thread_handle"
                        || HashmapImpl::isHashmapType(ss->typeName)
                        || (ss->typeName.rfind("chan<", 0) == 0 && ss->typeName.back() == '>');
                }
            }
        }
    }
    if (setStmt->value && !memberDeepCopy && memberHandleSource == nullptr && !srcIsManagedString && !targetIsRefBorrow
        && !targetIsRcShare && !srcIsSharedHandle && !srcIsResource) {
        consumeLocalDrop(setStmt->value.get());
    }

    // Expose the target variable's type so db.open_kv / sys.deserialize can infer
    // the value type.  For plain variables (propName empty) use the variable's own
    // type.  For `this.field` assignments (class member writes), look up the
    // field's declared type so that e.g. set:[<.kv, {call:[db.open_kv,...]}] with
    // member type "Kv<string:i32>" produces the correct val_size.
    if (propName.empty()) {
        ctx.deserializeTargetType = sym->typeName;
    } else if (baseName == "this" && !propName.empty()) {
        // Resolve field type from enclosing class
        if (!ctx.currentClassName.empty()) {
            auto cit = ctx.classes.find(ctx.currentClassKey());
            if (cit != ctx.classes.end()) {
                auto mit = cit->second.members.find(propName);
                if (mit != cit->second.members.end()) {
                    ctx.deserializeTargetType = mit->second.typeName;
                }
            }
        }
    } else if (propName.find('.') == std::string::npos) {
        // spec/29 §5: a typed field target (`obj.field`) also fixes the deserialized type
        std::string bcls = sym->typeName;
        if ((bcls.rfind("ptr<", 0) == 0 || bcls.rfind("ref<", 0) == 0) && bcls.back() == '>') {
            bcls = bcls.substr(4, bcls.size() - 5);
        }
        auto cit = ctx.classes.find(bcls);
        if (cit != ctx.classes.end()) {
            auto mit = cit->second.members.find(propName);
            if (mit != cit->second.members.end()) { ctx.deserializeTargetType = mit->second.typeName; }
        }
    } else {
        // No other case.
    }
    if (rejectVoidCallInit(ctx, setStmt->value.get(),
            "cannot assign to '" + targetStr + "'",
            setStmt->sourceNode)
        || rejectSysEnvInit(ctx, setStmt->value.get(), ctx.deserializeTargetType,
            "cannot assign to '" + targetStr + "' of type '" + ctx.deserializeTargetType + "'",
            setStmt->sourceNode)) {
        ctx.deserializeTargetType.clear();
        return;
    }
    // The ordinary variable reader materializes the legacy container struct. A member
    // assignment needs the owning handle instead (also for by-reference parameters).
    IRValue* val = nullptr;
    if (memberHandleSource != nullptr) {
        llvm::Value* const slot = (memberHandleSource->ir_alloca_inst != nullptr)
            ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(memberHandleSource->ir_alloca_inst))
            : memberHandleSource->alloca_inst;
        val = ctx.ir_gen->wrap(ctx.builder.CreateLoad(
            llvm::PointerType::get(ctx.context, 0), slot, "setf_source_handle"));
    } else {
        val = visitExpression(setStmt->value.get());
    }
    ctx.deserializeTargetType.clear();
    // spec/61 §7: was the RHS an OWNED string temp (interpolation/producer)? Captured BEFORE
    // consumeStringTemp clears it — a managed set MOVES an owned temp (assign_move) and COPIES a
    // borrow (assign_copy = dup).
    const bool rhsWasOwnedStringTemp = (val != nullptr)
        ? inStringTempStack(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val))) : false;
    // spec/61: a string temp assigned into a target is moved (target owns the char*) →
    // remove it from the statement-temp decref list (idempotent for non-temp values).
    if (val != nullptr) { consumeStringTemp(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val))); }
    if (val == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "Failed to evaluate value expression for assignment to: " + targetStr);
        return;
    }
    
    if (propName.empty()) {
        if (sym->is_const) {
             LOG_ERROR(ctx.fmtLoc() + "Cannot assign to const variable " + targetStr);
             return;
        }
        // spec/61 §5.5/§8: a fresh owned call result moved into an OWNED value-model local — release
        // the old value, then store (tests/lifetime/75, 9rooms `set [mat, match_get(...)]`).
        if (std::string(rebindCopyFn) == "aiml_ser_deep_copy_replace" && !sym->is_byref_arg && !ctx.kvGetCopy
            && (dynamic_cast<CallExpr*>(setStmt->value.get())) != nullptr) {   // get_copy yields the cache entry → deep copy below
            auto tci = ctx.classes.find(sym->typeName);
            llvm::Value* nv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            // A method call may hand back its result through a pointer instead of a struct value.
            if (tci != ctx.classes.end() && tci->second.serNodesVar != nullptr && tci->second.type != nullptr && nv != nullptr
                && (nv->getType() == tci->second.type || nv->getType()->isPointerTy())) {
                llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
                llvm::Value* const dst = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                if (nv->getType()->isPointerTy()) {   // capture before the release (alias-safe)
                    llvm::Value* const carrier = nv;
                    nv = ctx.builder.CreateLoad(tci->second.type, nv, "rebind_fresh");
                    // sys.deserialize hands back a malloc'd carrier — its fields moved, free the shell
                    if (static_cast<CallExpr*>(setStmt->value.get())->functionName == "sys.deserialize") {
                        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("free", ctx.builder.getVoidTy(), {p}), { carrier }));
                    }
                }
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                    {p, p, ctx.builder.getInt32Ty()}),
                    { dst, tci->second.serNodesVar, ctx.builder.getInt32(tci->second.serNodesCount) }));
                static_cast<void>(ctx.builder.CreateStore(nv, dst));
                return;
            }
        }
        // Enum-typed target must not receive a string (enum is i32 under the
        // hood — a string would silently coerce to garbage).  Require an
        // enum-literal (EnumName.value) or an int.
        if (ctx.enums.count(sym->typeName) != 0) {
            llvm::Value* const sv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            if (sv != nullptr && sv->getType()->isPointerTy()) {
                LOG_ERROR(ctx.fmtLoc() + "Cannot assign a string to enum-typed '" + targetStr +
                          "' (" + sym->typeName + ") — use " + sym->typeName + ".<value> or an int");
                return;
            }
        }
        // ── spec/61 §4.2: value-model set from a SHARING VIEW → DEEP COPY (not shallow) ──
        // `set [x, at(list,i)]` / `set [x, obj.field]` must give x an INDEPENDENT copy (value
        // semantics). A shallow store shares the container element's inline list/map heap; if x is
        // then RETURNED from a producer (load_entry_at → att_entry → aent) the caller owns that
        // shallow copy and its scope-drop double-frees the buffer with the container's own drop
        // (the 9rooms drive_ai_combat ZoneEntry double-free). Gated to sharing-view sources only:
        // a producer/owns-return call returns an already-independent owned temp (MOVE — deep-copying
        // it would leak the temp), and a same-type owned local is handled by the §4.2 block above.
        // AIML v2: a refcount-model local is a %M* reference — the v1 set-view DEEP-COPY (into an
        // inline struct slot) is wrong here (it would write a full struct into the 8-byte pointer
        // slot). The v2 rebind branch below (incref-new/decref-old, store the %M*) handles it.
        if (propName.empty() && !isDash && ctx.lifetimeDropsEnabled
            && !sym->is_global && !sym->is_byref_arg && !sym->is_const && !ctx.kvGetCopy
            && !ctx.isRefcountModel(sym->typeName)) {
            auto tciView = ctx.classes.find(sym->typeName);
            if (tciView != ctx.classes.end() && tciView->second.hasHeapFields
                && tciView->second.serNodesVar != nullptr && tciView->second.type != nullptr) {
                bool rhsIsView = false;
                Expr* const rv = setStmt->value.get();
                if ((dynamic_cast<AtExpr*>(rv)) != nullptr) {
                    rhsIsView = true;                          // container[index] → shared element view
                } else if (auto* const ce = dynamic_cast<CallExpr*>(rv); ce != nullptr) {
                    const std::string& fn = ce->functionName;
                    const size_t dp = fn.rfind('.');
                    std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                    if ((sn == "at" || sn == "get" || sn == "first" || sn == "last")
                        && !ctx.ownsReturnMatches(sn, sym->typeName)) {
                        rhsIsView = true;
                    }
                } else if (auto* const ve = dynamic_cast<VariableExpr*>(rv); ve != nullptr) {
                    if (ve->name.find('.') != std::string::npos || ve->name.find('<') != std::string::npos) {
                        rhsIsView = true;
                    }                      // member/field access
                } else {
                    // no other case
                }
                if (rhsIsView) {
                    llvm::Value* const rawVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    llvm::Type* const p = llvm::PointerType::get(ctx.context, 0);
                    llvm::Value* srcAddr = nullptr;
                    if (rawVal->getType()->isPointerTy()) {
                        srcAddr = rawVal;
                    } else {
                        llvm::AllocaInst* const tmp = ctx.createEntryAlloca(tciView->second.type, "set_view_src");
                        static_cast<void>(ctx.builder.CreateStore(rawVal, tmp));
                        srcAddr = tmp;
                    }
                    llvm::Value* const dst = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                    llvm::Function* const dc = ctx.getFunction(rebindCopyFn,
                        ctx.builder.getVoidTy(), {p, p, p, ctx.builder.getInt32Ty()});
                    static_cast<void>(ctx.builder.CreateCall(dc, { dst, srcAddr, tciView->second.serNodesVar,
                                                 ctx.builder.getInt32(tciView->second.serNodesCount) }));
                    sym->is_view_alias = false;   // now an INDEPENDENT copy → not a view
                    return;
                }
            }
        }
        // For a BY-REF container param (list/map/buffer passed by reference), the alloca
        // holds a POINTER to the struct — a struct-sized write must go THROUGH it, not
        // into the 8-byte pointer slot (which would clobber the pointer and overflow into
        // adjacent stack → corruption/crash).  Dereference once for such targets.  For a
        // plain local (own struct alloca) this is a no-op.
        llvm::Value* writeDest = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
        if (sym->is_byref_arg) {
            llvm::Type* const wptrTy = llvm::PointerType::get(ctx.context, 0);
            writeDest = ctx.builder.CreateLoad(wptrTy, writeDest, "byref_set_deref");
        }
        // spec/61 §5 (memV3): a container-HANDLE local reassigned (`set: [loc, src]`) must share/adopt
        // the HANDLE POINTER (incref/adopt src, release loc's OLD handle, store the pointer) — NOT
        // memcpy the {size,cap,data} struct, which shares src's data buffer so both loc and src free
        // it (effect_targetable `set etp = ent.passive_abilities` → double-free, test_creature_damage).
        // A borrow src (member/at) → incref; a plain-local src (consumeLocalDrop moved it above) or an
        // owned call-result → adopt (no incref). The OFF path keeps the struct memcpy below.
        if (ctx.memV3 && ctx.lifetimeDropsEnabled && ctx.isMemV3ContainerHandle(sym->typeName)) {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Type* const i32Ty = ctx.builder.getInt32Ty();
            llvm::Type* const i64Ty = ctx.builder.getInt64Ty();
            llvm::Value* const slot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));  // holds the handle ptr
            llvm::Value* newH = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            // a buffer local evaluates to its loaded struct — take the handle from the source slot
            bool srcSlotBorrow = false;
            if (newH != nullptr && !newH->getType()->isPointerTy()) {
                if (auto* const rv = dynamic_cast<VariableExpr*>(setStmt->value.get()); rv != nullptr) {
                    Symbol* const ss = (rv->name.find('.') == std::string::npos && rv->name.find('<') == std::string::npos)
                        ? resolveVariable(rv->name) : nullptr;
                    if (ss != nullptr && ctx.isMemV3ContainerHandle(ss->typeName)) {
                        llvm::Value* const sa = ss->alloca_inst != nullptr ? static_cast<llvm::Value*>(ss->alloca_inst)
                                                          : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(ss->ir_alloca_inst));
                        if (sa != nullptr) { newH = ctx.builder.CreateLoad(i8p, sa, "seth_src"); }
                        srcSlotBorrow = ss->is_param || ss->is_global || setTargetSharesLocalHandle(setStmt);   // borrow → share, not adopt
                    }
                }
            }
            if (newH != nullptr && newH->getType()->isPointerTy()) {
                std::string kind = sym->typeName.rfind("map<",0)==0 ? "map"
                    : ((sym->typeName=="buffer"||sym->typeName.rfind("buffer<",0)==0) ? "buffer" : "list");
                Expr* const rhs = setStmt->value.get();
                bool borrowSrc = false;
                if (auto* const rv = dynamic_cast<VariableExpr*>(rhs); rv != nullptr) {
                    borrowSrc = (rv->name.find('.') != std::string::npos || rv->name.find('<') != std::string::npos);
                    if (!borrowSrc) {
                        if (Symbol* const ss = resolveVariable(rv->name); ss != nullptr) {
                            borrowSrc = ss->is_param || ss->is_global   // spec/61 §8: share, the source keeps its ref
                                || (setTargetSharesLocalHandle(setStmt) && ctx.isMemV3ContainerHandle(ss->typeName));
                        }
                    }
                }
                else if ((dynamic_cast<AtExpr*>(rhs)) != nullptr) { borrowSrc = true; }
                else if (auto* const ce = dynamic_cast<CallExpr*>(rhs); ce != nullptr) {
                    // spec/61 §5.7: `.get`/`.at` of a nested container element is identical to `at` —
                    // the element keeps its handle, the binding increfs (test_list_list_inner_values).
                    const std::string& fn = ce->functionName;
                    const size_t dp = fn.rfind('.');
                    std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                    borrowSrc = dp != std::string::npos
                        && (sn == "get" || sn == "at" || sn == "first" || sn == "last")
                        && !ctx.ownsReturnMatches(sn, sym->typeName);
                } else {
                    // no other case
                }
                borrowSrc = borrowSrc || srcSlotBorrow;
                if (borrowSrc) {   // incref-new BEFORE release-old (self-assign safe)
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_"+kind+"_handle_incref", ctx.builder.getVoidTy(), {i8p}), { newH }));
                }
                llvm::Value* const oldH = ctx.builder.CreateLoad(i8p, slot, "seth_old");
                llvm::Value* const nullp = llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p));
                if (kind == "buffer") {
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_buffer_handle_release", ctx.builder.getVoidTy(), {i8p}), { oldH }));
                } else if (kind == "list") {
                    std::string en = sym->typeName.rfind("cascade<",0)==0 ? "i32" : sym->typeName.substr(5, sym->typeName.size()-6);
                    // spec/61 §5.5: release the old elements by their class (value models with heap
                    // fields included — elemKind 2 + descriptor), exactly like the scope drop.
                    int32_t ek = 0; int64_t es = 8; llvm::GlobalVariable* sn = nullptr; int32_t snc = 0;
                    classifyListElem(en, ek, es, sn, snc);
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_list_handle_release", ctx.builder.getVoidTy(), {i8p, i32Ty, i64Ty, i8p, i32Ty}),
                        { oldH, ctx.builder.getInt32(ek), ctx.builder.getInt64(es), sn != nullptr ? static_cast<llvm::Value*>(sn) : nullp, ctx.builder.getInt32(snc) }));
                } else {
                    std::string inr = sym->typeName.substr(4, sym->typeName.size()-5);
                    const size_t col = inr.find(':');
                    std::string kn = col==std::string::npos?inr:inr.substr(0,col);
                    std::string vn = col==std::string::npos?std::string("i32"):inr.substr(col+1);
                    const int32_t kk = (kn=="string")?1:0; const int32_t vk = (vn=="string")?1:(ctx.isRefcountModel(vn)?3:0);
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_map_handle_release", ctx.builder.getVoidTy(), {i8p, i32Ty, i64Ty, i32Ty, i64Ty, i8p, i32Ty}),
                        { oldH, ctx.builder.getInt32(kk), ctx.builder.getInt64(ctx.ptrStride()), ctx.builder.getInt32(vk), ctx.builder.getInt64(ctx.ptrStride()), nullp, ctx.builder.getInt32(0) }));
                }
                static_cast<void>(ctx.builder.CreateStore(newH, slot));
                return;
            }
        }
        if (sym->typeName.find("list<") == 0) {
            llvm::Value* const rawVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            if (rawVal->getType()->isPointerTy()) {
                // Builtin handler / alloca ptr → memcpy struct contents
                llvm::StructType* const listStructTy = ListImpl::getListStructType(ctx);
                const uint64_t structSize = ctx.module().getDataLayout().getTypeAllocSize(listStructTy);
                llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                llvm::Function* const memcpyFunc = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(memcpyFunc, {
                    writeDest,
                    rawVal,
                    ctx.getSizeConst(structSize)
                }));
            } else {
                // User function returns list struct value → store directly
                static_cast<void>(ctx.builder.CreateStore(rawVal, writeDest));
            }
            return;
        }
        if (sym->typeName.find("buffer<") == 0) {
            llvm::Type* const bufTy = ctx.getLLVMType("buffer");
            if (bufTy != nullptr) {
                const uint64_t structSize = ctx.module().getDataLayout().getTypeAllocSize(bufTy);
                llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                llvm::Function* const memcpyFunc = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(memcpyFunc, {
                    writeDest,
                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val)),
                    ctx.getSizeConst(structSize)
                }));
                return;
            }
        }
        if (sym->typeName.find("map<") == 0) {
            llvm::Type* const mapTy = ctx.getLLVMType(sym->typeName);
            if (mapTy != nullptr) {
                const uint64_t structSize = ctx.module().getDataLayout().getTypeAllocSize(mapTy);
                llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                llvm::Function* const memcpyFunc = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(memcpyFunc, {
                    writeDest,
                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val)),
                    ctx.getSizeConst(structSize)
                }));
                return;
            }
        }
        // User struct/class assigned from deserialized i8* heap pointer → memcpy
        // OR deep-copy when ctx.kvGetCopy is set (kv.get_copy pattern, see
        // doc/issue/kv_get_mutate_set_same_key_crash.md). visitDeclStmt has the
        // same logic for decl-with-init; this branch handles `set: [exp, kv.get_copy(...)]`
        // where exp was declared earlier without an initializer.
        // AIML v2: a refcount-model target is a %M* slot, NOT an inline struct — a struct memcpy
        // here would write the struct's bytes into the 8-byte pointer slot (storing the first field
        // as the "pointer"). The v2 rebind branch below stores the %M* reference instead.
        auto classIt = ctx.classes.find(sym->typeName);
        if (classIt != ctx.classes.end() && !classIt->second.isBuiltin && classIt->second.type != nullptr
            && !ctx.isRefcountModel(sym->typeName)) {
            llvm::StructType* const structTy = classIt->second.type;
            const uint64_t structSize = ctx.module().getDataLayout().getTypeAllocSize(structTy);
            llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* const rawVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            // Only act when the value is a pointer (i8* from deserializer), not a struct value
            if (rawVal->getType()->isPointerTy()) {
                const bool needsDeepCopy = ctx.kvGetCopy
                                     && classIt->second.hasHeapFields
                                     && classIt->second.serNodesVar != nullptr;
                if (needsDeepCopy) {
                    // Encode + decode round-trip → fresh heap allocations independent of cache;
                    // the plan decides whether the slot's old value is released (spec/61 §5.5).
                    llvm::Function* const fn = ctx.getFunction(rebindCopyFn,
                        ctx.builder.getVoidTy(),
                        {ptrTy, ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                    static_cast<void>(ctx.builder.CreateCall(fn, {
                        static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                        rawVal,
                        classIt->second.serNodesVar,
                        ctx.builder.getInt32(classIt->second.serNodesCount)
                    }));
                    ctx.kvGetCopy = false;
                    return;
                }
                llvm::Function* const memcpyFunc = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(memcpyFunc, {
                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                    rawVal,
                    ctx.getSizeConst(structSize)
                }));
                // Free the abandoned sys.deserialize carrier shell (see visitDeclStmt, spec/61 §3/§6.1).
                if (auto* const dc = llvm::dyn_cast<llvm::CallInst>(rawVal); dc != nullptr) {
                    if (auto* const cf = dc->getCalledFunction(); cf != nullptr) {
                        if (cf->getName().starts_with("__aiml_deser_")) {
                            static_cast<void>(ctx.builder.CreateCall(
                                ctx.getFunction("free", ctx.builder.getVoidTy(), {ptrTy}), {rawVal}));
                        }
                    }
                }
                return;
            }
        }
        // path type: auto-intern the value so pointer equality == path equality
        if (sym->typeName == "path") {
            llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
            llvm::Function* const internFn = ctx.getFunction("aiml_path_intern", i8p, {i8p});
            llvm::Value* const rawVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            llvm::Value* const interned = ctx.builder.CreateCall(internFn, {rawVal}, "path_interned");
            val = ctx.ir_gen->wrap(interned);
        }
        // String → int coercion: set: [x, "${str_var}"] where x is i32/i64
        // Null-safe: if pointer is null → 0 instead of crashing atoi(NULL)
        if (sym->typeName == "i32" || sym->typeName == "i64") {
            llvm::Value* const v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            if (v->getType()->isPointerTy()) {
                llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                const bool is32 = (sym->typeName == "i32");
                llvm::Type* const intTy = is32 ? ctx.builder.getInt32Ty() : ctx.builder.getInt64Ty();
                llvm::Value* const zero = is32 ? ctx.builder.getInt32(0)
                                         : static_cast<llvm::Value*>(ctx.builder.getInt64(0));
                llvm::Value* const isNull = ctx.builder.CreateIsNull(v, "str2i_null");
                llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
                llvm::BasicBlock* const nullBB  = llvm::BasicBlock::Create(ctx.context, "str2i_null_bb", parent);
                llvm::BasicBlock* const okBB    = llvm::BasicBlock::Create(ctx.context, "str2i_ok",      parent);
                llvm::BasicBlock* const mergeBB = llvm::BasicBlock::Create(ctx.context, "str2i_merge",   parent);
                static_cast<void>(ctx.builder.CreateCondBr(isNull, nullBB, okBB));
                ctx.builder.SetInsertPoint(nullBB);
                static_cast<void>(ctx.builder.CreateBr(mergeBB));
                ctx.builder.SetInsertPoint(okBB);
                llvm::Function* const fn = is32 ? ctx.getFunction("atoi",  ctx.builder.getInt32Ty(), {i8p})
                                          : ctx.getFunction("atoll", ctx.builder.getInt64Ty(), {i8p});
                llvm::Value* const callResult = ctx.builder.CreateCall(fn, {v}, is32 ? "str2i32_v" : "str2i64_v");
                static_cast<void>(ctx.builder.CreateBr(mergeBB));
                ctx.builder.SetInsertPoint(mergeBB);
                llvm::PHINode* phi = ctx.builder.CreatePHI(intTy, 2, is32 ? "str2i32" : "str2i64");
                phi->addIncoming(zero, nullBB);
                phi->addIncoming(callResult, okBB);
                val = ctx.ir_gen->wrap(phi);
            }
        }
        // Numeric coercion (int↔int, int→float, float→int)
        {
            llvm::Value* const sv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            if (sv != nullptr) {
                llvm::Type* const targetTy = ctx.getLLVMType(sym->typeName);
                if (targetTy != nullptr && targetTy != sv->getType()) {
                    if (targetTy->isIntegerTy() && sv->getType()->isIntegerTy()) {
                        const uint32_t dstBits = targetTy->getIntegerBitWidth();
                        const uint32_t srcBits = sv->getType()->getIntegerBitWidth();
                        if (dstBits < srcBits) {
                            val = ctx.ir_gen->wrap(ctx.builder.CreateTrunc(sv, targetTy, "trunc_narrow"));
                        }
                        else if (srcBits == 1) {
                            val = ctx.ir_gen->wrap(ctx.builder.CreateZExt(sv, targetTy, "zext_bool"));
                        }
                        else {
                            val = ctx.ir_gen->wrap(ctx.builder.CreateSExt(sv, targetTy, "sext_widen"));
                        }
                    } else if (targetTy->isFloatingPointTy() && sv->getType()->isIntegerTy()) {
                        val = ctx.ir_gen->wrap(ctx.builder.CreateSIToFP(sv, targetTy, "int_to_fp"));
                    } else if (targetTy->isIntegerTy() && sv->getType()->isFloatingPointTy()) {
                        val = ctx.ir_gen->wrap(coerceFloatToIntegral(ctx, sv, targetTy, sym->typeName));
                    } else if (targetTy->isFloatingPointTy() && sv->getType()->isFloatingPointTy()) {
                        val = ctx.ir_gen->wrap(ctx.builder.CreateFPCast(sv, targetTy, "fp_cast"));
                    } else {
                        // No other case.
                    }
                }
            }
        }
        {
            std::string mm = scalarStoreMismatch(ctx, sym->typeName,
                static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val)));
            if (!mm.empty()) {
                LOG_ERROR(ctx.fmtLoc() + "Incompatible assignment to '" + targetStr + "': " + mm);
                return;
            }
        }
        // spec/61 §7: managed string-local reassignment maintains "null | one owned RC ref" and frees
        // the OLD value (fixes the deckset-editor self-accumulation leak: build_card_text /
        // ability_block_cached / CardArtCache_fetch). An owned temp (interpolation/producer) is MOVED
        // (assign_move: store + decref old); a borrow is COPIED (assign_copy: dup + decref old). The
        // exact self-assignment `set:[x,x]` was already returned as a no-op above.
        // spec/61 §4 rule 3: a GLOBAL string slot also owns one ref (decl init is normalised) → a
        // rebind releases the old value exactly like a managed local.
        const bool globalStringSlot = ctx.memV3 && sym->is_global && sym->typeName == "string"
            && sym->lifetime != "persistent" && !sym->is_byref_arg;
        const bool ownedStringParam = sym->is_param && sym->paramOwnsRef && sym->typeName == "string";
        if (ctx.lifetimeDropsEnabled && (isManagedStringLocalSym(*sym) || globalStringSlot || ownedStringParam)) {
            if (sym->is_const) {
                LOG_ERROR(ctx.fmtLoc() + "Cannot assign to const variable " + targetStr);
                return;
            }
            llvm::Value* const newRaw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            llvm::Value* const slot   = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
            if (newRaw != nullptr && newRaw->getType()->isPointerTy()) {
                llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                // spec/61 §4 rule 6: a string LITERAL is static and never freed — the slot can
                // hold it as is (a move without a reference); only a runtime source needs §4.1.
                bool rhsIsLiteral = false;
                if (auto* const lit = dynamic_cast<LiteralExpr*>(setStmt->value.get()); lit != nullptr) { rhsIsLiteral = lit->type == "string"; }
                if (rhsWasOwnedStringTemp || rhsIsLiteral) {
                    llvm::Function* const mv = ctx.getFunction("aiml_str_assign_move",
                        ctx.builder.getVoidTy(), {i8p->getPointerTo(), i8p});
                    static_cast<void>(ctx.builder.CreateCall(mv, { slot, newRaw }));
                } else if (ctx.memV3) {
                    // spec/61 §4: a borrow is SHARED (incref), not dup'd. Secure-before-release in
                    // aiml_str_assign_share makes self-assignment a no-op. Immutable → same content.
                    llvm::Function* const sh = ctx.getFunction("aiml_str_assign_share",
                        ctx.builder.getInt32Ty(), {i8p->getPointerTo(), i8p});
                    static_cast<void>(ctx.builder.CreateCall(sh, { slot, newRaw }));
                } else {
                    llvm::Function* const cp = ctx.getFunction("aiml_str_assign_copy",
                        ctx.builder.getInt32Ty(), {i8p->getPointerTo(), i8p});
                    static_cast<void>(ctx.builder.CreateCall(cp, { slot, newRaw }));
                }
                return;
            }
        }
        // AIML v2 P5b: rebind a refcount-MODEL local (`set:[local, m]`). Store the new %M* with
        // incref-new-BEFORE-decref-old (self-alias `set:[x,x]` safe). A borrow source
        // (variable/at/member) is incref'd (share); an owned temp (new/producer call) MOVES (no
        // incref). The old reference is decref'd (freed at 0).
        if (ctx.isRefcountModel(sym->typeName)) {
            if (sym->is_const) { LOG_ERROR(ctx.fmtLoc() + "Cannot assign to const variable " + targetStr); return; }
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* newObj = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            llvm::Value* const slot   = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
            if (newObj != nullptr && newObj->getType()->isPointerTy()) {
                if (newObj->getType() != i8p) { newObj = ctx.builder.CreateBitCast(newObj, i8p, "set_modelptr"); }
                bool shareIncref = false;
                Expr* const rv = setStmt->value.get();
                if ((dynamic_cast<AtExpr*>(rv)) != nullptr) { shareIncref = true; }
                else if ((dynamic_cast<VariableExpr*>(rv)) != nullptr) { shareIncref = true; }
                else if (auto* const ce = dynamic_cast<CallExpr*>(rv); ce != nullptr) {
                    const std::string& fn = ce->functionName; const size_t dp = fn.rfind('.');
                    std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                    if ((sn == "at" || sn == "get" || sn == "first" || sn == "last")
                        && !ctx.ownsReturnMatches(sn, sym->typeName)) { shareIncref = true; }
                } else {
                    // No other case.
                }
                if (shareIncref) {
                    llvm::Function* const inc = ctx.getFunction("aiml_model_incref", ctx.builder.getVoidTy(), {i8p});
                    static_cast<void>(ctx.builder.CreateCall(inc, { newObj }));
                }
                if (ctx.lifetimeDropsEnabled) {
                    std::string bareRc = sym->typeName;   // spec/61 §5.5: shared<T> → class T
                    if (bareRc.rfind("shared<", 0) == 0 && bareRc.back() == '>') { bareRc = bareRc.substr(7, bareRc.size() - 8); }
                    auto ci = ctx.classes.find(bareRc);
                    if (ci != ctx.classes.end() && ci->second.serNodesVar != nullptr) {
                        llvm::Value* const oldObj = ctx.builder.CreateLoad(i8p, slot, "set_old_modelptr");
                        llvm::Function* const dref = ctx.getFunction("aiml_model_decref", ctx.builder.getVoidTy(),
                            {i8p, i8p, ctx.builder.getInt32Ty()});
                        static_cast<void>(ctx.builder.CreateCall(dref, { oldObj, ci->second.serNodesVar,
                                                       ctx.builder.getInt32(ci->second.serNodesCount) }));
                    }
                }
                static_cast<void>(ctx.builder.CreateStore(newObj, slot));
                return;
            }
        }
        {
            // a struct-returning call yields its temp's address: a math-value local (mat4/vec/quat)
            // copies the value, not the address (same as the member store, f5ef53b)
            static const std::set<std::string> mathLocals = {"vec2", "vec3", "vec4", "quat", "mat4", "ivec2", "ivec3"};
            llvm::Value* const sv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            llvm::Type* const lty = ctx.getLLVMType(sym->typeName);
            if (sv != nullptr && lty != nullptr && lty->isStructTy() && sv->getType()->isPointerTy() && mathLocals.count(sym->typeName) != 0) {
                val = ctx.ir_gen->wrap(ctx.builder.CreateLoad(lty, sv, "set_struct_val"));
            }
        }
        static_cast<void>(ctx.ir_gen->createStore(val, baseAlloca));
    } else {
        std::string className = sym->typeName;
        if ((className.rfind("ptr<", 0) == 0 || className.rfind("ref<", 0) == 0) && className.back() == '>') {
             className = className.substr(4, className.length() - 5);
        }
        
        llvm::Type* const llvmBaseElemTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(baseElemTy));
        if (isDash && (className.find("list<") == 0 || llvmBaseElemTy->isArrayTy())) {
            const size_t dashInProp = propName.find('-');
            if (dashInProp != std::string::npos) {
                LOG_ERROR(ctx.fmtLoc() + "Slice assignment is not supported yet: " + targetStr);
                return;
            }
            
            llvm::Value* idxVal = nullptr;
            try {
                idxVal = ctx.builder.getInt32(std::stoi(propName));
            } catch(...) {
                Symbol* const idxSym = resolveVariable(propName);
                if (idxSym != nullptr) {
                    IRValue* const idxAlloca = idxSym->ir_alloca_inst != nullptr ? idxSym->ir_alloca_inst : ctx.ir_gen->wrap(idxSym->alloca_inst);
                    IRType* const idxElemTy = idxSym->ir_element_type != nullptr ? idxSym->ir_element_type : ctx.ir_gen->wrapType(idxSym->element_type);
                    idxVal = ctx.builder.CreateLoad(static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(idxElemTy)), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(idxAlloca)));
                    if (idxVal->getType()->isIntegerTy(64)) { idxVal = ctx.builder.CreateTrunc(idxVal, ctx.builder.getInt32Ty()); }
                } else {
                    LOG_ERROR(ctx.fmtLoc() + "Invalid list index for set: " + propName);
                    return;
                }
            }
            
            llvm::Value* elemPtr = nullptr;
            if (llvmBaseElemTy->isArrayTy()) {
                elemPtr = ctx.builder.CreateInBoundsGEP(llvmBaseElemTy, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), {ctx.builder.getInt32(0), idxVal});
            } else {
                // Resolve the inner element type (e.g. "list<i32>" → i32).
                // sym->element_type is the list *container* struct, not the element type.
                llvm::Type* innerElemTy = llvmBaseElemTy; // fallback
                if (className.find("list<") == 0 && className.back() == '>') {
                    std::string innerName = className.substr(5, className.length() - 6);
                    llvm::Type* const resolved = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(innerName)));
                    if (resolved != nullptr) { innerElemTy = resolved; }
                }
                // spec/61 §5: a memV3 list (LOCAL or GLOBAL, both is_byref_arg) slot holds the handle
                // POINTER, not the {size,cap,data} struct — load it before GEP, else the pointer bytes
                // are strided as the struct → element write corrupts memory (test_list `set:[lst-0,v]`).
                llvm::Value* listBase = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                if (sym->is_byref_arg) {
                    auto* const i8pH = ctx.builder.getInt8Ty()->getPointerTo();
                    listBase = ctx.builder.CreateLoad(i8pH, listBase, "conh_dashset");
                }
                elemPtr = ListImpl::getElementPtr(ctx, listBase, idxVal, innerElemTy);
            }
            static_cast<void>(ctx.builder.CreateStore(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val)), elemPtr));
            return;
        }
        
        // Try resolvePropertyWritePtr first — handles both shallow (a.b) and deep (a.b.c) chains.
        {
            Symbol tmpBaseSym;
            tmpBaseSym.typeName        = sym->typeName;
            tmpBaseSym.ir_alloca_inst  = baseAlloca;
            tmpBaseSym.ir_element_type = baseElemTy;
            std::string finalTypeName;
            IRValue* const targetGep = resolvePropertyWritePtr(&tmpBaseSym, propName, finalTypeName);
            if (targetGep != nullptr) {
                // Interface-typed member from a fresh box: `set: [obj.iface, {new: Concrete}]`
                // or from a box held by a variable: `set: [obj.iface, concrete]` (its drop is
                // already consumed above, the member owns it from here)
                // (spec/58 §12.2, and any interface).  The slot is a fat pointer
                // {obj, vtable}; storing the bare object pointer made the first call
                // through it jump to address 0.  Upcast exactly as the decl site does.
                if ((finalTypeName.rfind("ptr<", 0) == 0 || finalTypeName.rfind("ref<", 0) == 0) &&
                    finalTypeName.back() == '>') {
                    std::string ifq = finalTypeName.substr(4, finalTypeName.size() - 5);
                    std::string concrete;
                    if (auto* const ne = dynamic_cast<NewExpr*>(setStmt->value.get()); ne != nullptr) {
                        concrete = ne->typeName;
                    } else if (auto* const ve = dynamic_cast<VariableExpr*>(setStmt->value.get());
                               ve != nullptr && ve->name.find('.') == std::string::npos) {
                        const Symbol* const source = resolveVariable(ve->name);
                        if (source != nullptr && source->typeName.size() > 5 && source->typeName.back() == '>' &&
                            (source->typeName.rfind("ptr<", 0) == 0 || source->typeName.rfind("ref<", 0) == 0)) {
                            concrete = source->typeName.substr(4, source->typeName.size() - 5);
                        }
                    } else {
                        // No other case.
                    }
                    llvm::Value* const raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    if (!concrete.empty() && raw != nullptr && raw->getType()->isPointerTy() &&
                        (ctx.interfaces.count(ifq) != 0 || ctx.interfaces.count(ctx.qualify(ifq)) != 0)) {
                        std::string cls = ctx.classes.count(concrete) != 0 ? concrete : ctx.qualify(concrete);
                        llvm::Type* const fty = ctx.getLLVMType(finalTypeName);
                        if (ctx.classes.count(cls) != 0 && fty != nullptr && fty->isStructTy()) {
                            llvm::Value* const fat = buildInterfaceUpcast(raw, "ptr<" + cls + ">", llvm::cast<llvm::StructType>(fty));
                            if (fat != nullptr) {
                                static_cast<void>(ctx.builder.CreateStore(fat, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep))));
                                return;
                            }
                            LOG_ERROR(ctx.fmtLoc() + "class '" + cls + "' does not implement interface '" + ifq + "'");
                            return;
                        }
                    }
                }
                // Enum-typed member must not receive a string (see top-level path).
                if (!finalTypeName.empty() && ctx.enums.count(finalTypeName) != 0) {
                    llvm::Value* const sv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    if (sv != nullptr && sv->getType()->isPointerTy()) {
                        LOG_ERROR(ctx.fmtLoc() + "Cannot assign a string to enum-typed '" + targetStr +
                                  "' (" + finalTypeName + ") — use " + finalTypeName + ".<value> or an int");
                        return;
                    }
                }
                const bool stored = (ctx.memV3 && ctx.lifetimeDropsEnabled)
                    ? emitResourceStore(finalTypeName, setStmt->value.get(),
                                        static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val)),
                                        static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep)))
                    : false;
                if (stored) {
                    return;
                }
                // AIML v2 P5b: store into a refcount-MODEL field (`set:[parent.model_field, m]`). The
                // slot holds a %M*; store the new pointer with incref-new-BEFORE-decref-old (self-alias
                // safe). A borrow source (variable/at/member) is incref'd (share); an owned temp
                // (new/producer) MOVES. Bypasses the container/deep-copy paths below.
                if (ctx.isRefcountModel(finalTypeName)) {
                    auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                    llvm::Value* const dstSlot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep));
                    llvm::Value* newObj  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    if (newObj != nullptr && newObj->getType()->isPointerTy()) {
                        if (newObj->getType() != i8p) { newObj = ctx.builder.CreateBitCast(newObj, i8p, "setf_modelptr"); }
                        bool shareIncref = false;
                        Expr* const rv = setStmt->value.get();
                        if ((dynamic_cast<AtExpr*>(rv)) != nullptr) { shareIncref = true; }
                        else if ((dynamic_cast<VariableExpr*>(rv)) != nullptr) { shareIncref = true; }
                        else if (auto* const ce = dynamic_cast<CallExpr*>(rv); ce != nullptr) {
                            const std::string& fn = ce->functionName; const size_t dp = fn.rfind('.');
                            std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                            if ((sn == "at" || sn == "get" || sn == "first" || sn == "last")
                                && !ctx.ownsReturnMatches(sn, finalTypeName)) { shareIncref = true; }
                        } else {
                            // No other case.
                        }
                        if (shareIncref) {
                            llvm::Function* const inc = ctx.getFunction("aiml_model_incref", ctx.builder.getVoidTy(), {i8p});
                            static_cast<void>(ctx.builder.CreateCall(inc, { newObj }));
                        }
                        if (ctx.lifetimeDropsEnabled) {
                            std::string bareRcF = finalTypeName;   // spec/61 §5.5: shared<T> → class T
                            if (bareRcF.rfind("shared<", 0) == 0 && bareRcF.back() == '>') { bareRcF = bareRcF.substr(7, bareRcF.size() - 8); }
                            auto ci = ctx.classes.find(bareRcF);
                            if (ci != ctx.classes.end() && ci->second.serNodesVar != nullptr) {
                                llvm::Value* const oldObj = ctx.builder.CreateLoad(i8p, dstSlot, "setf_old_modelptr");
                                llvm::Function* const dref = ctx.getFunction("aiml_model_decref", ctx.builder.getVoidTy(),
                                    {i8p, i8p, ctx.builder.getInt32Ty()});
                                static_cast<void>(ctx.builder.CreateCall(dref, { oldObj, ci->second.serNodesVar,
                                                               ctx.builder.getInt32(ci->second.serNodesCount) }));
                            }
                        }
                        static_cast<void>(ctx.builder.CreateStore(newObj, dstSlot));
                        return;
                    }
                }
                // spec/61 §5.5/§6.1: an owning ptr<T> FIELD receiving a fresh box (`{new: T}`, an owning
                // call) or a moved ptr local: secure the new box, release the old one, store.
                if (ctx.memV3 && ctx.lifetimeDropsEnabled && finalTypeName.rfind("ptr<", 0) == 0
                    && finalTypeName.back() == '>') {
                    std::string boxed = finalTypeName.substr(4, finalTypeName.size() - 5);
                    auto bci = ctx.classes.find(boxed);
                    Expr* const rv = setStmt->value.get();
                    bool fresh = dynamic_cast<NewExpr*>(rv) != nullptr;
                    if (auto* const fc = dynamic_cast<CallExpr*>(rv); fc != nullptr) {
                        const size_t dp = fc->functionName.rfind('.');
                        std::string sn = (dp == std::string::npos) ? fc->functionName : fc->functionName.substr(dp + 1);
                        fresh = ctx.ownsReturnMatches(sn, finalTypeName);
                    }
                    if (auto* const ve = dynamic_cast<VariableExpr*>(rv); ve != nullptr) {
                        if (ve->name.find('.') == std::string::npos) {
                            if (Symbol* const rs = resolveVariable(ve->name); rs != nullptr) { fresh = rs->typeName == finalTypeName && !rs->is_param; }
                        }
                    }
                    llvm::Value* const dstSlot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep));
                    llvm::Value* const newP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    if (fresh && bci != ctx.classes.end() && bci->second.type != nullptr && ctx.classGroupContainers.count(boxed) == 0
                        && ctx.cascadeClasses.count(boxed) == 0 && dstSlot != nullptr && newP != nullptr && newP->getType()->isPointerTy()) {
                        auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                        llvm::Value* const oldP = ctx.builder.CreateLoad(i8p, dstSlot, "fbox_old");
                        llvm::Function* const fn = ctx.builder.GetInsertBlock()->getParent();
                        llvm::BasicBlock* const relBB = llvm::BasicBlock::Create(ctx.context, "fbox_rel", fn);
                        llvm::BasicBlock* const doneBB = llvm::BasicBlock::Create(ctx.context, "fbox_done", fn);
                        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateAnd(ctx.builder.CreateIsNotNull(oldP),
                                                 ctx.builder.CreateICmpNE(oldP, newP)), relBB, doneBB));
                        ctx.builder.SetInsertPoint(relBB);
                        if (bci->second.hasHeapFields && bci->second.serNodesVar != nullptr) {
                            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                                {i8p, i8p, ctx.builder.getInt32Ty()}),
                                { oldP, bci->second.serNodesVar, ctx.builder.getInt32(bci->second.serNodesCount) }));
                        }
                        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p}), { oldP }));
                        static_cast<void>(ctx.builder.CreateBr(doneBB));
                        ctx.builder.SetInsertPoint(doneBB);
                        static_cast<void>(ctx.builder.CreateStore(newP, dstSlot));
                        return;
                    }
                }
                // spec/61 §5 rule 1 (memV3): `set:[obj.field, src]` where field is a CONTAINER
                // SHARES the handle (incref new, decref old, store) — a mutation through either
                // field is then visible through the other (probe 24). The RHS was evaluated to the
                // source handle (resolveProperty loads a container field/local's handle).
                if (ctx.memV3 && ctx.isMemV3ContainerHandle(finalTypeName)) {
                    auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                    // Resolve the storage slot, not the loaded receiver handle.
                    std::string slotTy;
                    IRValue* const slotIR = resolvePropertyWritePtr(&tmpBaseSym, propName, slotTy, true);
                    llvm::Value* const dstSlot = slotIR != nullptr ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(slotIR)) : nullptr;
                    llvm::Value* const newH = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    // Some legacy builtins (ai.embedding_lookup) still return inline structs.
                    // Keep their existing lowering; named container sources above are handles.
                    if (dstSlot != nullptr && newH != nullptr && newH->getType()->isPointerTy()) {
                        std::string kind = finalTypeName.rfind("map<", 0) == 0 ? "map"
                            : ((finalTypeName == "buffer" || finalTypeName.rfind("buffer<", 0) == 0) ? "buffer" : "list");
                        // Secure the new reference before dropping the old one, including self-aliases.
                        // A FRESH owned call result has no other owner → adopt it (tests/lifetime/77).
                        // spec/61 §8: any non-accessor call result is an owning reference.
                        const bool adoptFresh = dynamic_cast<CallExpr*>(setStmt->value.get()) != nullptr
                            && !isContainerAccessorCall(ctx, setStmt->value.get(), finalTypeName);
                        if (!adoptFresh) {
                            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_" + kind + "_handle_incref",
                                ctx.builder.getVoidTy(), {i8p}), {newH}));
                        }
                        if (ctx.lifetimeDropsEnabled) {
                            int32_t nc = 0;
                            llvm::GlobalVariable* const descriptor = elemHandleSerNodes(finalTypeName, nc);
                            if (descriptor == nullptr) {
                                LOG_ERROR(ctx.fmtLoc() + "Missing container release descriptor: " + finalTypeName);
                                return;
                            }
                            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded",
                                ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()}),
                                {dstSlot, descriptor, ctx.builder.getInt32(nc)}));
                        }
                        static_cast<void>(ctx.builder.CreateStore(newH, dstSlot));
                        return;
                    }
                }
                // spec/61 §7.0 — RELEASE the member's PREVIOUS value before overwriting it, so a
                // repeated assignment (poll_board_state's `<.board_state = …`, take_gone_players's
                // `<.entries = kept`) does not leak the prior heap. SCOPE (important): only a
                // `this`-rooted member store of a CONTAINER (list/map/buffer) or a heap-owning MODEL.
                //   • `this`-member only: a class member exclusively owns its heap (assignment already
                //     Moves/DeepCopies into it). A `local.field` store (e.g. `ent.player_id` where
                //     `ent` is a shallow `at(<.list, i)` element view) may ALIAS a container element,
                //     so freeing "the old value" there would double-free the shared element.
                //   • container/model only: string/scalar/enum/ptr fields either own no heap or are
                //     handled by their own store path (the string-field incref); releasing them here
                //     would double-decref a shared string (the reconnect double-free).
                if (ctx.lifetimeDropsEnabled && baseName == "this" && !finalTypeName.empty()) {
                    bool relHeap = finalTypeName.rfind("list<", 0) == 0
                                || finalTypeName.rfind("map<", 0) == 0
                                || finalTypeName.rfind("buffer<", 0) == 0;
                    if (!relHeap) {
                        auto rci = ctx.classes.find(finalTypeName);
                        relHeap = (rci != ctx.classes.end() && !rci->second.isBuiltin
                                   && rci->second.hasHeapFields);
                    }
                    if (relHeap) {
                        llvm::Value* const dstRel = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep));
                        llvm::Value* const rawV   = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                        llvm::Value* const srcRel = (rawV != nullptr && rawV->getType()->isPointerTy()) ? rawV : nullptr;
                        static_cast<void>(emitContainerFieldFree(dstRel, srcRel, finalTypeName));
                    }
                }
                // Apply integer narrowing/widening for final member type
                if (!finalTypeName.empty()) {
                    llvm::Value* const sv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    if (sv != nullptr && sv->getType()->isIntegerTy()) {
                        llvm::Type* const targetTy = ctx.getLLVMType(finalTypeName);
                        if (targetTy != nullptr && targetTy->isIntegerTy() && targetTy != sv->getType()) {
                            const uint32_t dstBits = targetTy->getIntegerBitWidth();
                            const uint32_t srcBits = sv->getType()->getIntegerBitWidth();
                            if (dstBits < srcBits) {
                                val = ctx.ir_gen->wrap(ctx.builder.CreateTrunc(sv, targetTy, "trunc_member"));
                            }
                            else if (srcBits == 1) {
                                val = ctx.ir_gen->wrap(ctx.builder.CreateZExt(sv, targetTy, "zext_member"));
                            }
                            else {
                                val = ctx.ir_gen->wrap(ctx.builder.CreateSExt(sv, targetTy, "sext_member"));
                            }
                        }
                    }
                }
                // ── Struct-content copy for list<T>/buffer<T>/map<K:V> fields ────
                // For these types, resolveProperty (used to evaluate the RHS) and
                // the RHS-as-VariableExpr path return a POINTER to the inline
                // struct, not a loaded value.  A plain `store ptr, targetGep`
                // would overwrite only the first 8 bytes of the destination's
                // inline struct — leaving size/capacity correct but data garbage
                // (or vice versa).  Use memcpy for the full struct width.
                //
                // Note: this is a shallow copy.  The destination shares heap
                // data with the source — same semantics as `decl: [s, T, src]`.
                // For deep copy use kv.get_copy / aiml_ser_deep_copy paths.
                const bool isInlineHeapStruct =
                    finalTypeName.rfind("list<",   0) == 0 ||
                    finalTypeName.rfind("buffer<", 0) == 0 ||
                    finalTypeName.rfind("map<",    0) == 0;
                if (isInlineHeapStruct) {
                    llvm::Type* const fieldTy = ctx.getLLVMType(finalTypeName);
                    llvm::Value* const srcPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    llvm::Value* const dstPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep));
                    if (fieldTy != nullptr && srcPtr != nullptr && srcPtr->getType()->isPointerTy()) {
                        // spec/61 §7.0 — a plain struct memcpy is a SHALLOW copy: the destination
                        // field would share the source's heap buffer (data/keys/vals).  When the
                        // source is NOT a fresh owned local (plan → DeepCopy: a borrow/param/view,
                        // e.g. `dat.produces = req.produces`), DEEP-COPY the container so the
                        // destination owns an INDEPENDENT buffer — then the destination model can
                        // keep its scope-drop with no double-free (was the 9rooms create_bundle
                        // crash) AND no leak.  For an owned-local source (Move) the shallow memcpy
                        // is correct: consumeLocalDrop(value) has already transferred ownership.
                        const bool deep_copied = memberDeepCopy ? emitContainerFieldDeepCopy(dstPtr, srcPtr, finalTypeName) : false;
                        if (deep_copied) {
                            return;
                        }
                        // MOVE case (owned-local source, shallow struct memcpy). The member's prior
                        // value was already released by the centralized member-field free above, so
                        // this memcpy writes into a zeroed field; the moved-in source's own scope-drop
                        // was consumed by consumeLocalDrop → no double-free, no leak.
                        uint64_t sz = ctx.module().getDataLayout().getTypeAllocSize(fieldTy);
                        // Related models may be assigned to each other
                        // (modelsInheritanceRelated) -- then they only share the
                        // PREFIX, and at most as much may be copied
                        // as the SOURCE has.  If the source is the base, the
                        // copy otherwise read past its end: the garbage landed
                        // in the target's own fields and crashed on the
                        // next access (SIGSEGV, measured 2026-11-21;
                        // regression tests/test_model_init_from_base.aiml, case
                        // "field as target").  The same ailment as in the decl path,
                        // just one statement further on.
                        {
                            std::string srcTn = declaredTypeOfExpr(setStmt->value.get());
                            if ((srcTn.rfind("ptr<", 0) == 0 || srcTn.rfind("ref<", 0) == 0)
                                && srcTn.back() == '>') {
                                srcTn = srcTn.substr(4, srcTn.size() - 5);
                            }
                            auto srcCi = ctx.classes.find(srcTn);
                            if (srcCi != ctx.classes.end() && srcCi->second.type != nullptr) {
                                const uint64_t srcSz = ctx.module().getDataLayout()
                                                     .getTypeAllocSize(srcCi->second.type);
                                if (srcSz < sz) { sz = srcSz; }
                            }
                        }
                        llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                        llvm::Function* const mcf = ctx.getFunction("memcpy", ptrTy,
                            {ptrTy, ptrTy, ctx.getSizeType()});
                        static_cast<void>(ctx.builder.CreateCall(mcf, {dstPtr, srcPtr, ctx.getSizeConst(sz)}));
                        return;
                    }
                }
                // ── User model/class field assigned from a HEAP POINTER
                // (kv.get_copy / deserializer i8*).  A plain `store ptr` writes
                // only the first 8 bytes (the pointer) into the destination
                // struct → garbage.  Deep-copy when kv.get_copy was the source
                // (independent heap, see kv_getcopy_nested_slot backlog),
                // otherwise memcpy the full struct width.  When `val` is a
                // struct VALUE (nested-assign of a loaded struct) we fall
                // through to createStore, which is correct.
                {
                    auto cIt = ctx.classes.find(finalTypeName);
                    if (cIt != ctx.classes.end() && !cIt->second.isBuiltin && cIt->second.type != nullptr) {
                        // Model target ← plain variable of a DIFFERENT model type is almost always
                        // a bug (silent wrong-size memcpy). Run this check FIRST so the Increment C
                        // fast-path below cannot bypass it (finding #3).
                        bool srcIsPtrLike = false;   // finding #2: a ptr<T>/ref<T> source variable
                        if (auto* const rve = dynamic_cast<VariableExpr*>(setStmt->value.get()); rve != nullptr) {
                            if (rve->name.find('.') == std::string::npos) {
                                if (Symbol* const rs = resolveVariable(rve->name); rs != nullptr) {
                                    if (rs->typeName.rfind("ptr<", 0) == 0 || rs->typeName.rfind("ref<", 0) == 0) {
                                        srcIsPtrLike = true;
                                    }
                                    if (!srcIsPtrLike && rs->typeName != finalTypeName &&
                                        ctx.classes.count(rs->typeName) != 0 &&
                                        !ctx.classes[rs->typeName].isBuiltin &&
                                        !modelsInheritanceRelated(ctx, rs->typeName, finalTypeName)) {
                                        LOG_ERROR(ctx.fmtLoc() + "Incompatible assignment to '" + targetStr +
                                            "': target is model '" + finalTypeName + "' but the value is unrelated model '" +
                                            rs->typeName + "'");
                                        return;
                                    }
                                }
                            }
                        }
                        // spec/61 §7.0 (Increment C) fast-path: the plan says this member store
                        // copies a borrowed/view/param source → deep-copy from the source's ADDRESS
                        // so the member owns an INDEPENDENT heap. Skipped for a ptr<T>/ref<T> source
                        // (finding #2: emitLValueAddress would give the pointer SLOT, not the pointee
                        // model — those fall through to the pointer-aware logic below).
                        // A deep copy runs over the TARGET's serialisation
                        // nodes.  If the source is only the BASE, these
                        // nodes describe fields that do not exist in it at all -- the
                        // walk keeps reading past its end and crashes
                        // (SIGSEGV, measured 2026-11-21).  Related models share
                        // only the prefix; then the flat path further below applies,
                        // which is clamped to the source size.
                        // A BASE value into a derived FIELD is ambiguous: what
                        // should happen to the target's own fields?  The
                        // path there first frees the whole target memory and
                        // then copies -- with a smaller source the
                        // own fields then point to freed memory (SIGSEGV, measured
                        // 2026-11-21).  Instead of inventing a meaning, the
                        // form is rejected; `decl: [x, Derived, base]` and the
                        // assignment to a VARIABLE are described and tested
                        // (spec/15, tests/test_model_init_from_base.aiml).
                        {
                            std::string srcTn = declaredTypeOfExpr(setStmt->value.get());
                            if ((srcTn.rfind("ptr<", 0) == 0 || srcTn.rfind("ref<", 0) == 0)
                                && !srcTn.empty() && srcTn.back() == '>') {
                                srcTn = srcTn.substr(4, srcTn.size() - 5);
                            }
                            if (!srcTn.empty() && srcTn != finalTypeName
                                && ctx.classes.count(srcTn) != 0
                                && modelIsAncestor(ctx, finalTypeName, srcTn)) {
                                LOG_ERROR(ctx.fmtLoc(setStmt->sourceNode)
                                    + "a value of the BASE model '" + srcTn + "' cannot be assigned to"
                                      " a field of the derived model '" + finalTypeName + "': the"
                                      " derived type's own fields have no defined meaning here"
                                      " (spec/15). Assign the shared fields one by one, or build the"
                                      " value with `decl: [x, " + finalTypeName + ", <base>]` and"
                                      " assign that.");
                                return;
                            }
                        }
                        if (memberDeepCopy && !srcIsPtrLike
                            && cIt->second.hasHeapFields && cIt->second.serNodesVar != nullptr) {
                            std::string lvTy;
                            IRValue* const srcAddr = emitLValueAddress(setStmt->value.get(), lvTy);
                            if (srcAddr != nullptr) {
                                llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                                // spec/61 §4.4.5: RELEASE the member's previous heap before overwriting —
                                // else a re-assigned / default-init value-model FIELD leaks its old
                                // container handles (the match-view per-poll leak: `set out.match =
                                // view_buf`). *_replace encodes src FIRST, then frees dst, so a self/
                                // aliasing copy stays safe; a zero-init field frees to a no-op.
                                llvm::Function* const fn = ctx.getFunction("aiml_ser_deep_copy_replace",
                                    ctx.builder.getVoidTy(), {ptrTy, ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                                static_cast<void>(ctx.builder.CreateCall(fn, {
                                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep)),
                                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(srcAddr)),
                                    cIt->second.serNodesVar,
                                    ctx.builder.getInt32(cIt->second.serNodesCount) }));
                                return;
                            }
                        }
                        llvm::Value* const srcPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                        if (srcPtr != nullptr && srcPtr->getType()->isPointerTy()) {
                            llvm::StructType* const structTy = cIt->second.type;
                            llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                            llvm::Value* const dstPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep));
                            // spec/61 §7.0 (Increment C): deep-copy when kv.get_copy sourced it
                            // OR the ownership plan says this store copies a borrowed/view/param
                            // source (memberDeepCopy) → the member owns an INDEPENDENT heap, so a
                            // later recursive free of the aggregate cannot double-free a shared
                            // sub-heap (fixes the shared value-model member-store double-free).
                            // spec/61 §5.5: a sys.deserialize carrier is a fresh owned value → move its
                            // fields into the member (old field released first), free the shell
                            if (auto* const dce = dynamic_cast<CallExpr*>(setStmt->value.get()); dce != nullptr) {
                                if (dce->functionName == "sys.deserialize" && cIt->second.serNodesVar != nullptr) {
                                    const uint64_t dsz = ctx.module().getDataLayout().getTypeAllocSize(structTy);
                                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                                        {ptrTy, ptrTy, ctx.builder.getInt32Ty()}),
                                        { dstPtr, cIt->second.serNodesVar, ctx.builder.getInt32(cIt->second.serNodesCount) }));
                                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()}),
                                        {dstPtr, srcPtr, ctx.getSizeConst(dsz)}));
                                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("free", ctx.builder.getVoidTy(), {ptrTy}), {srcPtr}));
                                    ctx.kvGetCopy = false;
                                    return;
                                }
                            }
                            const bool needsDeepCopy = (ctx.kvGetCopy || memberDeepCopy)
                                                 && cIt->second.hasHeapFields
                                                 && cIt->second.serNodesVar != nullptr;
                            if (needsDeepCopy) {
                                // spec/61 §4.4.5: release the member's previous heap first (see the
                                // fast-path above) — a re-assigned / default-init value-model field
                                // otherwise leaks its old container handles per store (match-view leak).
                                llvm::Function* const fn = ctx.getFunction("aiml_ser_deep_copy_replace",
                                    ctx.builder.getVoidTy(),
                                    {ptrTy, ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                                static_cast<void>(ctx.builder.CreateCall(fn, {
                                    dstPtr, srcPtr,
                                    cIt->second.serNodesVar,
                                    ctx.builder.getInt32(cIt->second.serNodesCount)
                                }));
                                ctx.kvGetCopy = false;
                                return;
                            }
                            uint64_t sz = ctx.module().getDataLayout().getTypeAllocSize(structTy);
                            // Related models only share the PREFIX: if the
                            // source is the base, at most its size may
                            // be copied.  Otherwise the copy reads past the
                            // end of the source, and the garbage lands in the
                            // target's own fields -- SIGSEGV on the next
                            // access (measured 2026-11-21, case "field as target"
                            // in tests/test_model_init_from_base.aiml).
                            {
                                std::string srcTn = declaredTypeOfExpr(setStmt->value.get());
                                if ((srcTn.rfind("ptr<", 0) == 0 || srcTn.rfind("ref<", 0) == 0)
                                    && !srcTn.empty() && srcTn.back() == '>') {
                                    srcTn = srcTn.substr(4, srcTn.size() - 5);
                                }
                                auto srcCi2 = ctx.classes.find(srcTn);
                                if (srcCi2 != ctx.classes.end() && srcCi2->second.type != nullptr) {
                                    const uint64_t ssz = ctx.module().getDataLayout()
                                                       .getTypeAllocSize(srcCi2->second.type);
                                    if (ssz < sz) { sz = ssz; }
                                }
                            }
                            // spec/61 §5.5/§4.4.5: this is the MOVE path (an owned/producer struct value,
                            // not a borrowed/view/param source — those took deep_copy_replace above). Before
                            // overwriting the field, RELEASE its previous heap, else a re-assigned value-model
                            // FIELD leaks its old container/string handles per store (the per-poll render-tree
                            // leak: `set holder.cur = mock_state_from_match(...)`, fill_hand→MockState). src is
                            // an INDEPENDENT producer/owned temp (never a view of dst here), so free-before-
                            // copy is safe; the distinct-IR-value guard skips a trivial self-store.
                            if (cIt->second.hasHeapFields && cIt->second.serNodesVar != nullptr && dstPtr != srcPtr) {
                                llvm::Function* const frf = ctx.getFunction("aiml_ser_free_decoded",
                                    ctx.builder.getVoidTy(), {ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                                static_cast<void>(ctx.builder.CreateCall(frf, { dstPtr, cIt->second.serNodesVar,
                                    ctx.builder.getInt32(cIt->second.serNodesCount) }));
                            }
                            llvm::Function* const mcf = ctx.getFunction("memcpy", ptrTy,
                                {ptrTy, ptrTy, ctx.getSizeType()});
                            static_cast<void>(ctx.builder.CreateCall(mcf, {dstPtr, srcPtr, ctx.getSizeConst(sz)}));
                            return;
                        }
                    }
                }
                {
                    std::string mm = scalarStoreMismatch(ctx, finalTypeName,
                        static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val)));
                    if (!mm.empty()) {
                        LOG_ERROR(ctx.fmtLoc() + "Incompatible assignment to '" + targetStr + "': " + mm);
                        return;
                    }
                }
                // spec/61 §7.0 — a STRING field stored from a BORROWED source (memberDeepCopy: a
                // member-access / param field, e.g. `mock.name = cdat.name`) shares the source's
                // refcounted buffer. The destination model must own an INDEPENDENT reference, else
                // when the source model is dropped (aiml_ser_free_decoded decref's its strings) the
                // stored copy dangles (the 9rooms deck-editor card-title/artwork UAF). incref here;
                // the destination model's own drop decref's it, keeping the count balanced. (Move
                // cases — memberDeepCopy=false — consume the source local instead, no incref.)
                //
                // BUT only a NAMED source (a VariableExpr: a plain local, a member-access like
                // `cdat.name`, or a borrowed param) genuinely SHARES an existing refcounted buffer.
                // A fresh OWNED temp — string interpolation `"..${x}.."`, a call result, a string
                // literal — is classified DeepCopy here too (its origin is Unknown, not Owned), but
                // it TRANSFERS its single reference into the member: increfing it leaks one ref (the
                // temp is never decref'd), and increfing a .rodata literal corrupts the byte before
                // it. So gate the incref on a VariableExpr source. (Owned-local sources take the
                // Move path — memberDeepCopy=false — and never reach here.)
                // spec/61 §7: a managed string LOCAL source is copied into the member (its consume was
                // skipped, so it stays owned) → the member needs its own incref'd ref, regardless of
                // memberDeepCopy. The existing memberDeepCopy case covers borrowed member/param sources.
                // AIML v2: a refcount-model PARENT always deep-frees its string fields at its kind-7
                // decref, so a borrowed (VariableExpr) string stored into one MUST be incref'd —
                // regardless of the v1 memberDeepCopy analysis (which does not always flag it). Else
                // the parent's decref frees a string still owned elsewhere (the do_deal_damage
                // `mst.source_iid = ctx.source_iid` premature-free: mst's decref freed ctx's iid, so
                // the next effect's read saw garbage). OFF: isRefcountModel=false → v1 condition.
                // spec/61 §5.4: the same applies to a container/store READ (`map.get`,
                // `list.at`, `kv.get`, …).  It is a CALL, so the VariableExpr test below misses
                // it, and the "a call result is a fresh owned temp that transfers its single
                // reference" assumption is wrong for it: the container keeps the only ownership.
                // Without an incref the field dangles as soon as the source container is released
                // (aidoc: `set: [entry.name, { call: [methods.get, last] }]` printed a chart id
                // out of the reused block).  An owned temp is never incref'd — it would leak the
                // transferred reference.
                //
                // Ask `rhsWasOwnedStringTemp` (captured right after the RHS was evaluated), NOT the
                // statement-temp list: `consumeStringTemp` emptied that list ~900 lines above, so a
                // query here always said "not a temp" and the incref fired on top of an already
                // owned value.  `{ at: [names, i] }` on a `list<string>` is BOTH a borrow read (so
                // borrowReadInfo matches) AND an owned temp (visitAtExpr increfs the element and
                // registers it) → it got a second reference that nobody released: 1 string leaked
                // per `set: [model.field, { at: [list, i] }]` (9rooms Starter-Seeding, probes in
                // 9rooms_v2/leak_probes/starter_seed_20261025).  `map.get`/`kv.get` register no
                // temp, so they keep their incref and 322e0a0 stays intact.
                bool borrowReadSrc = isContainerBorrowRead(setStmt->value.get())
                    && !rhsWasOwnedStringTemp;
                // spec/61 §4.1: a string member of a RUNTIME struct (`run.step_key`,
                // `ev.method`) belongs to the runtime, which releases its reference itself —
                // the field must take its own, or the runtime's release frees the field's
                // string (and a later drop of the field releases the runtime's).
                if (!borrowReadSrc && !rhsWasOwnedStringTemp) {
                    borrowReadSrc = isRuntimeStructMemberRead(setStmt->value.get());
                }
                if (finalTypeName == "string"
                    && ((dynamic_cast<VariableExpr*>(setStmt->value.get()) != nullptr
                         && (memberDeepCopy || srcIsManagedString || ctx.isRefcountModel(sym->typeName)))
                        || borrowReadSrc)) {
                    llvm::Value* const sv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    if (sv != nullptr && sv->getType()->isPointerTy()) {
                        // spec/61 §4.1: share a managed source, copy a foreign one.
                        llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                        llvm::Function* const sh = ctx.getFunction("aiml_str_share", i8p, {i8p});
                        val = ctx.ir_gen->wrap(ctx.builder.CreateCall(sh, { sv }, "field_share"));
                    }
                }
                // spec/61 §7.0: a bare string LITERAL source is a raw .rodata pointer (no refcount
                // header). Stored into a model string field, aiml_ser_free_decoded later decref's it →
                // reads the byte at `-8` → segfault (test_any_deck_draw / on_death_zone_fallback /
                // listptr_inplace_kv). Dup it into a refcounted, decref-safe buffer so the member owns
                // an independent reference (mirrors coerceOrStoreFieldDefault's default-init dup). Only
                // the bare literal needs this: interpolation / call-result temps are already owned
                // refcounted strings that TRANSFER their single ref, and a VariableExpr source is
                // incref'd above. Drops-on only — drops-off never frees the field, so no dup is needed.
                if (ctx.lifetimeDropsEnabled && finalTypeName == "string") {
                    if (auto* const lit = dynamic_cast<LiteralExpr*>(setStmt->value.get()); lit != nullptr) {
                        if (lit->type == "string") {
                            llvm::Value* const sv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                            if (sv != nullptr && sv->getType()->isPointerTy()) {
                                llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                                llvm::Function* const dupFn = ctx.getFunction("aiml_str_dup", i8p, {i8p});
                                val = ctx.ir_gen->wrap(ctx.builder.CreateCall(dupFn, { sv }, "str_lit_member_dup"));
                            }
                        }
                    }
                }
                // spec/61 §7 (memV3): overwriting an OWNED string field must release the previous
                // value, else the old string leaks on every re-set (probe 09: each iteration
                // overwrote the default "big"/"idx" without freeing it → 2 leaks/iteration). `val`
                // was already dup'd (literal) / incref'd (VariableExpr) / is an owned transfer
                // (interp/call) above, so loading the old value, storing the new, then decref-ing the
                // old is self-assign safe. memV3-gated → OFF/v2 codegen byte-identical.
                // spec/61 §5.4: this includes a VIEW-alias base (`ecur = at(list,i)`): CopyRetain
                // incref'd its string fields at the decl, so the old value is ecur's OWN reference —
                // skipping the decref leaked it once the write-back replaced the slot
                // (9rooms ConnRegistry.touch, tests/lifetime/68).
                if (ctx.memV3 && ctx.lifetimeDropsEnabled && finalTypeName == "string") {
                    llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                    llvm::Value* const tg  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep));
                    llvm::Value* const oldv = ctx.builder.CreateLoad(i8p, tg, "str_field_old");
                    static_cast<void>(ctx.ir_gen->createStore(val, targetGep));
                    llvm::Function* const dc = ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8p});
                    static_cast<void>(ctx.builder.CreateCall(dc, { oldv }));
                    return;
                }
                // spec/61 §5.5/§4.4.5: a value-model struct-VALUE store into a heap-owning field (a
                // producer/owned-move source reaches this loaded-struct path — views/params were
                // deep_copy_replace'd above). RELEASE the field's previous heap before overwriting, else
                // the old value's container/string handles leak per re-assign (the per-poll render-tree
                // leak: `set holder.cur = mock_state_from_match(...)`, fill_hand→MockState). Includes a
                // view-alias base: CopyRetain owns its field refs (like the string case above;
                // tests/lifetime/70). src is an independent producer/move value here.
                {
                    llvm::Value* const sv2 = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    auto fci = ctx.classes.find(finalTypeName);
                    if (ctx.memV3 && ctx.lifetimeDropsEnabled && sv2 != nullptr && sv2->getType()->isStructTy()
                        && fci != ctx.classes.end() && fci->second.hasHeapFields && fci->second.serNodesVar != nullptr) {
                        llvm::Type* const p8 = llvm::PointerType::get(ctx.context, 0);
                        llvm::Value* const tg2 = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(targetGep));
                        llvm::Function* const frf = ctx.getFunction("aiml_ser_free_decoded",
                            ctx.builder.getVoidTy(), {p8, p8, ctx.builder.getInt32Ty()});
                        static_cast<void>(ctx.builder.CreateCall(frf, { tg2, fci->second.serNodesVar,
                            ctx.builder.getInt32(fci->second.serNodesCount) }));
                    }
                }
                // spec/42: a path field holds the interned (immortal) path, like a path local — never
                // the borrowed string it was assigned from (that string dies with its owner)
                if (finalTypeName == "path") {
                    llvm::Value* const pv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    if (pv != nullptr && pv->getType()->isPointerTy()) {
                        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                        llvm::Function* const internFn = ctx.getFunction("aiml_path_intern", i8p, {i8p});
                        val = ctx.ir_gen->wrap(ctx.builder.CreateCall(internFn, {pv}, "fld_path_interned"));
                    }
                }
                // spec/13 §6: numeric value conversion into the field's type (never raw bits)
                {
                    llvm::Value* const sv3 = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                    llvm::Type* const fty = ctx.getLLVMType(finalTypeName);
                    static const std::set<std::string> mathValues = {"vec2", "vec3", "vec4", "quat", "mat4", "ivec2", "ivec3"};
                    if (sv3 != nullptr && fty != nullptr && fty->isStructTy() && sv3->getType()->isPointerTy() && mathValues.count(finalTypeName) != 0) {
                        // a struct-returning call yields its temp's address: copy the value, not the address
                        val = ctx.ir_gen->wrap(ctx.builder.CreateLoad(fty, sv3, "fld_struct_val"));
                    }
                    else if (sv3 != nullptr && fty != nullptr && sv3->getType() != fty) {
                        llvm::Type* const sty = sv3->getType();
                        if (fty->isFloatingPointTy() && sty->isIntegerTy() && !sty->isIntegerTy(1)) {
                            val = ctx.ir_gen->wrap(ctx.builder.CreateSIToFP(sv3, fty, "fld_i2f"));
                        }
                        else if (fty->isFloatingPointTy() && sty->isFloatingPointTy()) {
                            val = ctx.ir_gen->wrap(ctx.builder.CreateFPCast(sv3, fty, "fld_fcast"));
                        }
                        else if (fty->isIntegerTy() && sty->isFloatingPointTy()) {
                            val = ctx.ir_gen->wrap(coerceFloatToIntegral(ctx, sv3, fty, finalTypeName));
                        }
                        else if (fty->isIntegerTy() && sty->isIntegerTy()) {
                            const uint32_t db = fty->getIntegerBitWidth();
                            const uint32_t sb = sty->getIntegerBitWidth();
                            val = ctx.ir_gen->wrap(db < sb ? ctx.builder.CreateTrunc(sv3, fty, "fld_trunc")
                                : sb == 1 ? ctx.builder.CreateZExt(sv3, fty, "fld_zext")
                                : ctx.builder.CreateSExt(sv3, fty, "fld_sext"));
                        } else {
                            // No other case.
                        }
                    } else {
                        // no other case
                    }
                }
                static_cast<void>(ctx.ir_gen->createStore(val, targetGep));
                return;
            }
        }

        // Builtin property setter for handle types (e.g. resp.status, resp.body)
        if (!className.empty() && ctx.classes.count(className) != 0) {
            auto& classInfo = ctx.classes[className];
            if (classInfo.isBuiltin && classInfo.builtinSetters.count(propName) != 0) {
                llvm::Value* const baseVal = ctx.builder.CreateLoad(
                    ctx.builder.getInt8Ty()->getPointerTo(),
                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), "bs_load");
                classInfo.builtinSetters.at(propName)(ctx, baseVal, val);
                return;
            }
        }
        LOG_ERROR(ctx.fmtLoc() + "Undefined property for set: " + targetStr);
    }
}
void Compiler::visitExprStmt(ExprStmt* exprStmt) {
    // spec/61 §5.4: a bare `list.pop` statement discards the popped element — flag it so the pop
    // handler releases the element's owned heap (aiml_list_pop_free) instead of leaking it. Only the
    // DIRECT statement expression sets this (a pop nested as a call argument is consumed, not
    // discarded); the pop handler clears the flag when it consumes it.
    bool popDiscard = false;
    if (auto* const call = dynamic_cast<CallExpr*>(exprStmt->expr.get()); call != nullptr) {
        const std::string& fn = call->functionName;
        const size_t dot = fn.rfind('.');
        if (dot != std::string::npos && fn.substr(dot + 1) == "pop" && call->args.empty()) {
            popDiscard = true;
        }
    }
    const bool savedPop = ctx.popResultDiscarded;
    ctx.popResultDiscarded = popDiscard;
    IRValue* const dv = visitExpression(exprStmt->expr.get());
    ctx.popResultDiscarded = savedPop;
    auto resource = (dynamic_cast<CallExpr*>(exprStmt->expr.get())) != nullptr ? glOperandType(exprStmt->expr.get()) : "";
    if (auto* const pc = dynamic_cast<CallExpr*>(exprStmt->expr.get()); pc != nullptr) {
        if (pc->functionName == "sys.exe" || pc->functionName == "sys.process_attach") { resource = "process"; }
    }
    if (dv != nullptr && ctx.lifetimeDropsEnabled && resource == "process") {   // spec/23 §5.2: discarded handle
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_process_release", ctx.builder.getVoidTy(), {ctx.builder.getPtrTy()}),
            {static_cast<llvm::Value*>(ctx.ir_gen->unwrap(dv))}));
        return;
    }
    if (dv != nullptr && ctx.lifetimeDropsEnabled && (resource == "gl_buffer" || resource == "gl_vao")) {
        auto* const raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(dv));
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(resource == "gl_buffer" ? "aiml_gl_buffer_delete" : "aiml_gl_vao_delete",
            ctx.builder.getVoidTy(), {ctx.builder.getPtrTy()}), {raw}));
        return;
    }
    std::string ct = ownedContainerCallType(exprStmt->expr.get());   // discarded owning container ref
    if (dv != nullptr && !ct.empty()) { releaseContainerHandle(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(dv)), ct); }
    // spec/61 §9.2: a discarded producer value-model result is owned by the caller → free its heap.
    auto* const dc = dynamic_cast<CallExpr*>(exprStmt->expr.get());
    if (dv != nullptr && dc != nullptr && ctx.lifetimeDropsEnabled) {
        std::string mt;
        if (auto* const fi = resolveCallTarget(dc->functionName); fi != nullptr) { if (fi->ownsReturn) { mt = fi->returnTypeName; } }
        else {
            const size_t dp = dc->functionName.rfind('.');
            std::string sn = (dp == std::string::npos) ? dc->functionName : dc->functionName.substr(dp + 1);
            auto it = ctx.ownsReturnFnTypes.find(sn);
            if (ctx.ownsReturnFns.count(sn) != 0 && it != ctx.ownsReturnFnTypes.end() && it->second.size() == 1) {
                mt = *it->second.begin();
            }
        }
        auto ci = mt.empty() ? ctx.classes.end() : ctx.classes.find(mt);
        llvm::Value* const rv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(dv));
        if (ci != ctx.classes.end() && ci->second.hasHeapFields && ci->second.serNodesVar != nullptr && ci->second.type != nullptr
            && !ctx.isRefcountModel(mt) && ctx.classGroupContainers.count(mt) == 0 && rv != nullptr) {
            llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* addr = nullptr;
            if (rv->getType()->isStructTy()) {
                addr = ctx.createEntryAlloca(rv->getType(), "discard_model");
                static_cast<void>(ctx.builder.CreateStore(rv, addr));
            } else if (rv->getType()->isPointerTy()) {
                addr = rv;   // method path: struct already spilled to a temp
            } else {
                // No other case.
            }
            if (addr != nullptr) { static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                          {i8p, i8p, ctx.builder.getInt32Ty()}),
                          { addr, ci->second.serNodesVar, ctx.builder.getInt32(ci->second.serNodesCount) })); }
        }
    }
}
static void emitScopeDrop(CompilerContext& ctx, const CompilerContext::ScopeDrop& it);  // defined below
void Compiler::visitRetStmt(RetStmt* retStmt) {
    // spec/10: `return: [a, b]` is a LIST LITERAL -- `return: [{ +: [x, 1] }]` on the other hand is
    // the ONE value in sequence notation, and that is how it is written everywhere in the corpus.  The parser
    // cannot tell the two apart (it does not know the return type), so it is decided
    // here: without a container return type the single element is let through, several
    // are an error.  A single element that ITSELF has the return type
    // (`return: [my_list]`) is let through as well, not a list inside the list.
    if (auto* const retLit = dynamic_cast<BufferLiteralExpr*>(retStmt->value.get()); retLit != nullptr) {
        const std::string& rtDecl = ctx.currentFunctionReturnType;
        const bool willListe = rtDecl.rfind("list<", 0) == 0 || rtDecl.rfind("buffer", 0) == 0;
        bool durchlass = !willListe;
        // ONE element in a function that returns a container: is that
        // a literal ("eins") -- then a container with one element -- or the
        // finished container itself?
        //
        // It is decided by the element's type, and `""` (not determinable, so
        // a CALL) means let through.  Exactly this made nine tests fail on 2026-11-21:
        // `return: [{ call: [bytes.concat, ...] }]` in a
        // `buffer<u8>` function was read as a container literal whose
        // element type nobody can determine (test_bytes, test_pipeline_*).  Before
        // the rule the compiler let EVERY single case through -- for calls
        // it stays that way.
        if (willListe && retLit->elements.size() == 1) {
            Expr* const eins = retLit->elements[0].get();
            const std::string et = declaredTypeOfExpr(eins);
            const bool istLiteral = dynamic_cast<LiteralExpr*>(eins) != nullptr;
            if (et == rtDecl) { durchlass = true; }              // already the container
            else if (!istLiteral && et.empty()) { durchlass = true; } else {
                // No other case.
            }  // call: the whole container
        }
        if (durchlass) {
            if (retLit->elements.size() == 1) {
                std::unique_ptr<Expr> innen = std::move(retLit->elements[0]);
                retStmt->value = std::move(innen);
            } else if (retLit->elements.empty()) {
                // `return: []` without a list return type is the bare exit from the
                // function -- it is written that way 118 times in the corpus (tests/venv/kontor_stub.aiml
                // and everywhere in datacreatures).  A non-void body then falls into
                // the existing diagnostic "Empty return statement in non-void function".
                retStmt->value.reset();
            } else {
                LOG_ERROR(ctx.fmtLoc(retStmt->sourceNode) + "return: [...] with "
                          + std::to_string(retLit->elements.size()) + " values, but the"
                          " return type '" + rtDecl + "' is not a list<T> (spec/10).");
            }
        }
    }
    // The move below only applies to THIS return path: paths compiled after it (e.g. the rest of a
    // loop body around a conditional `return x`) must keep x's drop → restore the frames afterwards.
    struct CleanupRestore { CompilerContext& c; std::vector<std::vector<CompilerContext::ScopeDrop>> saved;
                            ~CleanupRestore() { c.cleanupStack = std::move(saved); } } cleanupRestore{ctx, ctx.cleanupStack};
    // spec/61 (A3): returning a local moves it to the caller → do not drop it here. This runs BEFORE
    // the value is loaded, so a managed string return uses ERASE mode (nullManagedStringSlot=false):
    // the value is captured afterwards and the returned value's owner is exempted from cleanup.
    if (retStmt->value && ctx.memV3 && ctx.lifetimeDropsEnabled
        && (ctx.currentFunctionReturnType.rfind("chan<", 0) == 0
            || HashmapImpl::isHashmapType(ctx.currentFunctionReturnType))) {
        emitResourceBindTransfer(ctx.currentFunctionReturnType, retStmt->value.get(), nullptr);
    }
    if (retStmt->value) { consumeLocalDrop(retStmt->value.get(), /*nullManagedStringSlot=*/false); }
    llvm::Function* const currentFunc = ctx.builder.GetInsertBlock()->getParent();
    llvm::Type* const retTy = currentFunc->getReturnType();

    // spec/61 §6 (P2a return-cleanup) — ENABLED, gated by the §4 dataflow. Frees in-scope owned
    // locals before the return terminator (so consumed params / list / map / model locals that
    // never reach normal block exit are not leaked on the return path). Two safety layers:
    //   (1) mayDrop() against the return's exit facts suppresses shared-VIEW slots (fixes the
    //       intra-function case, test_list_list_inner_values);
    //   (2) Increment C deep-copies value-model member-stores of borrowed sources, so an owned
    //       aggregate has no internal shallow sharing to double-free (test_class_member_shared_tensor);
    //   plus the returned value's own owner is exempted (§6.2) so `return x.field` is safe.
    const OwnershipPlan* retPlan = ctx.ownershipPlan;
    const FlowState* retExit = nullptr;
    if (retPlan != nullptr) {
        auto ee = retPlan->earlyExits.find(retStmt);
        if (ee != retPlan->earlyExits.end()) { retExit = &ee->second; }
    }
    OwnershipId retBaseId = NoOwnership;
    // AIML v2 (P4): `return <model_local>` is a MOVE — the callee hands its reference to the caller,
    // so the returned model's kind-7 decref must NOT fire on the return path. Record its alloca.
    llvm::Value* retModelAddr = nullptr;
    // spec/61 §5 (memV3): `return <container-local>` returns the HANDLE pointer (share/move to the
    // caller). Capture the local's slot so (a) we return the loaded handle ptr and (b) its handle
    // drop is exempted on the return path (a move — the caller takes the ref).
    llvm::Value* retContainerSlot = nullptr;
    bool retContainerIsParam = false;   // spec/61 §8: a returned container-handle PARAM is a borrow → share (incref)
    if (auto* const rv = dynamic_cast<VariableExpr*>(retStmt->value.get()); rv != nullptr) {
        std::string base = rv->name;
        const size_t dot = base.find('.');
        if (dot != std::string::npos) { base = base.substr(0, dot); }   // `x.field` → exempt owner x
        if (Symbol* const bs = resolveVariable(base); bs != nullptr) {
            retBaseId = bs->ownershipId;
            if (dot == std::string::npos && ctx.isRefcountModel(bs->typeName) && bs->ir_alloca_inst != nullptr) {
                retModelAddr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(bs->ir_alloca_inst));
            }
            if (dot == std::string::npos && bs->is_byref_arg
                && ctx.isMemV3ContainerHandle(bs->typeName) && bs->ir_alloca_inst != nullptr) {
                retContainerSlot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(bs->ir_alloca_inst));
                // a parameter's own call reference moves out (spec/61 §8); a global / persistent
                // local keeps its ref → share
                retContainerIsParam = bs->is_global || bs->lifetime == "persistent"
                    || (bs->is_param && !(ctx.memV3 && ctx.lifetimeDropsEnabled));
            }
        }
    }
    // Only alias-safe return shapes may run the cleanup; otherwise the returned value's
    // provenance is unclear, so the return path is left leaking (under-drop, safe):
    //   • void / scalar-typed return (cannot alias heap);
    //   • a VariableExpr return whose OWNER is provably Owned at the return (a genuine move-out,
    //     exempted below). Finding #1: a VIEW/borrow variable is NOT Owned here → cleanup is
    //     skipped, so we never free the owner whose heap the returned view aliases.
    const bool retScalar = retTy != nullptr && !retTy->isVoidTy() && !retTy->isPointerTy() && !retTy->isStructTy();
    bool retBaseOwned = false;
    if (retExit != nullptr && retBaseId != AIML::AST::NoOwnership) {
        auto it = retExit->slots.find(retBaseId);
        if (it != retExit->slots.end() && it->second.origin == AIML::AST::Origin::Owned) {
            retBaseOwned = true;
        }
    }
    // spec/61 §6.2: a `return: { call: <producer> }` hands back a FRESH owned value — a str.*/list
    // builtin alloc'd with an rc-1 header, or a user fn in ownsReturnFns returning an owned box. The
    // callee produced it, so it CANNOT alias any of THIS function's locals → dropping them on the
    // return path is safe (and required: else a `list<string>` split-local declared before
    // `return: head.trim` leaks — grai run_replace/match_key_of, the container never freed on any
    // exit). Restricted to KNOWN producers so `return: obj.borrow_view()` (a view into a local) still
    // conservatively skips cleanup.
    bool retFreshOwned = false;
    if (auto* const rcx = dynamic_cast<CallExpr*>(retStmt->value.get()); rcx != nullptr) {
        const std::string& fn = rcx->functionName;
        const size_t dp = fn.rfind('.');
        std::string shortName = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
        const bool builtinFresh = shortName == "substr" || shortName == "lower" || shortName == "upper"
            || shortName == "title" || shortName == "trim" || shortName == "replace"
            || shortName == "split" || shortName == "slice";
        if (builtinFresh || ctx.stringProducerFns.count(shortName) != 0
            || ctx.ownsReturnMatches(shortName, ctx.currentFunctionReturnType)) {
            retFreshOwned = true;
        }
        // `return: [{ call: [bytes.concat, head, tail] }]`: a new buffer — the locals it was
        // built from are not part of it and must be released on this path (they leaked).
        if (ctx.memV3 && ctx.currentFunctionReturnType.rfind("buffer", 0) == 0
            && CompilerContext::isFreshBufferBuiltin(fn)) {
            retFreshOwned = true;
        }
    }
    // spec/61 §6.2: `return "..${x}.."` — a string INTERPOLATION allocates a FRESH str_concat buffer
    // that cannot alias any of this function's locals (it copies their content), exactly like a
    // producer-call return. Without this, safeToCleanup stays false for an interpolation return and
    // the function's owned-string locals read by the interpolation are never dropped on the return
    // path → leak (hash_password_new salt+derived, leak_probes/round3 §2; any producer returning a
    // composed string). Marking it fresh-owned lets emitReturnCleanup drop those siblings (mayDrop-
    // gated, so a still-shared view is not freed); the returned concat temp is moved out, not dropped.
    if ((dynamic_cast<StringInterpolationExpr*>(retStmt->value.get())) != nullptr) {
        retFreshOwned = true;
    }
    // spec/61 §6.2: `return: ["a", "b"]` -- a list/buffer literal is a FRESH
    // container.  It cannot alias a local of this function (it copies its
    // contents), so the return path may clean up the siblings, and the
    // container itself is handed out.
    if ((dynamic_cast<BufferLiteralExpr*>(retStmt->value.get())) != nullptr) {
        retFreshOwned = true;
    }
    // spec/61 §4/§8 diagnostic (finding-1 class): a function that returns a FRESH string (an
    // interpolation, a string builtin like substr/trim/…, or a producer-call result) but is NOT
    // declared `producer` hands the caller a newly-owned string that the caller treats as a BORROW
    // (keeps its own copy) → the new string is never freed and leaks per call (cap_first, pluralize,
    // the ability-text chain owner_object_phrase/eff_owner_str/…). Warn so it gets `{ type: string,
    // lifetime: producer }` — the compiler then moves/materializes the result correctly (§4).
    // A BORROW return (retFreshOwned == false, e.g. `return param`) is balanced and is NOT flagged.
    // Suppress a deliberate case with `static_off: ["fresh_string_return"]`.
    if (retFreshOwned && ctx.currentFunctionReturnType == "string" && !ctx.currentFunctionOwnsReturn
        && std::find(ctx.currentFunctionStaticOff.begin(), ctx.currentFunctionStaticOff.end(),
                     "fresh_string_return") == ctx.currentFunctionStaticOff.end()) {
        // Show the source name with a dot: method names are stored as `Class_method`
        // (ast_compiler.cpp: `cls->name + "_" + method`), so split on the KNOWN class name
        // (unambiguous — class names may themselves contain '_'). Free functions stay as-is.
        std::string dispName = ctx.currentFunctionName;
        if (!ctx.currentClassName.empty()) {
            const std::string pfx = ctx.currentClassName + "_";
            if (dispName.rfind(pfx, 0) == 0) {
                dispName = ctx.currentClassName + "." + dispName.substr(pfx.size());
            }
        }
        LOG_WARNING(ctx.fmtLoc() + "fresh string return without `lifetime: producer`: '" +
            dispName + "' creates a new string and returns it. Without `producer` the "
            "caller assumes the string belongs to someone else and keeps its own copy, so the new "
            "string is never freed and leaks on every call (spec/61 §4/§8). Declare the return "
            "`{ type: string, lifetime: producer }` so the caller takes ownership. If the string is "
            "deliberately borrowed (returned from somewhere else, not newly created), suppress this "
            "with static_off [\"fresh_string_return\"].");
    }
    // spec/61 §6.2 (T1): `return <owned value-model LOCAL>.<string field>` hands back a string that
    // ALIASES the local's heap. The generic owner-exemption in emitReturnCleanup (below) would skip
    // the WHOLE local's drop to protect that returned string → leaking its SIBLING heap fields on
    // every call (auth_service pid_for leaked User.email/password_hash/display_name/salt/roles on
    // EVERY authenticated request — ~1KB/request). Detect this shape so we can instead INCREF the
    // returned string (it then survives the owner's deep-free) and drop the owner FULLY (freeing the
    // siblings). Net refcount of the returned string is unchanged (incref +1, deep-free decref −1).
    // String-only (incref = aiml_str_incref, which is null/rodata/immortal-safe); value models only
    // (a refcount ptr<>/shared<> local is a kind-7 decref, order-independent, never exempted here).
    // Gate on `lifetime: producer` (currentFunctionOwnsReturn): only then does the caller ADOPT
    // the returned string (no incref), so incref(+1)+owner-deep-free(−1)+caller-drop(−1) balances
    // to 0. A non-producer string return is a BORROW (caller increfs) — returning a field of a
    // to-be-freed local is an inherent dangling borrow there; the user must mark it producer.
    bool retStrFieldOfOwnedModel = false;
    if (ctx.currentFunctionOwnsReturn && retBaseOwned && retModelAddr == nullptr
        && ctx.currentFunctionReturnType == "string") {
        if (auto* const rv = dynamic_cast<VariableExpr*>(retStmt->value.get()); rv != nullptr) {
            const size_t dot = rv->name.find('.');
            if (dot != std::string::npos && rv->name.find('<') == std::string::npos) {
                std::string mbase = rv->name.substr(0, dot);
                if (Symbol* const mbs = resolveVariable(mbase); mbs != nullptr) {
                    // an owned ptr<T> box local (kind-4 box drop) is handled like an owned value model
                    std::string mtn = mbs->typeName;
                    const bool boxBase = mtn.rfind("ptr<", 0) == 0 && mtn.back() == '>';
                    if (boxBase) { mtn = mtn.substr(4, mtn.size() - 5); }
                    auto ci = ctx.classes.find(mtn);
                    if (!mbs->is_byref_arg && ci != ctx.classes.end()
                        && (ci->second.isModel || boxBase) && ci->second.hasHeapFields && !ci->second.isBuiltin
                        && ctx.classGroupContainers.count(mtn) == 0 && ctx.cascadeClasses.count(mtn) == 0
                        && !ctx.isRefcountModel(mtn)) {
                        retStrFieldOfOwnedModel = true;
                    }
                }
            }
        }
    }
    // spec/61 §4/§8 (producer materialization): a `lifetime: producer` STRING function that returns a
    // BORROWED value — a string param, or a string field of a borrowed base (retBaseOwned == false),
    // and not already fresh (retFreshOwned) nor the owned-model-field incref case
    // (retStrFieldOfOwnedModel) — must MATERIALIZE the producer's freshness guarantee: dup the
    // returned string so the caller adopts an INDEPENDENT owned buffer. Without it the result shares
    // the borrowed buffer and the caller's adopt-then-drop double-frees / reads freed memory (the
    // `return: eff` / `return: cnt` UAF: assemble_ability, pluralize — leak_probes round8 §1/§2).
    // Only under producer (the caller ADOPTS the result); a non-producer string return stays a borrow
    // the caller increfs. This honors an EXPLICIT annotation — NOT a general return auto-classifier.
    // A container accessor (`at`, `.get/.at/.first/.last`) yields the container's own element — a
    // borrow even though it is a call (spec/61 §8: a producer never returns the callee's live handle).
    bool retAccessorBorrow = dynamic_cast<AtExpr*>(retStmt->value.get()) != nullptr;
    if (auto* const rc = dynamic_cast<CallExpr*>(retStmt->value.get()); rc != nullptr) {
        const std::string& fn = rc->functionName;
        const size_t dp = fn.rfind('.');
        std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
        retAccessorBorrow = dp != std::string::npos && isBorrowingAccessor(ctx, fn, sn, "string");
    }
    const bool retProducerBorrowedString =
        ctx.currentFunctionOwnsReturn && ctx.currentFunctionReturnType == "string"
        && !retStrFieldOfOwnedModel
        && ((!retFreshOwned && !retBaseOwned && dynamic_cast<VariableExpr*>(retStmt->value.get()) != nullptr)
            || retAccessorBorrow);
    // AIML v2 (P4): returning a refcount model is alias-safe to clean up — the returned object is
    // exempted by retModelAddr (a move), and every other local's kind-7 decref is order-independent.
    // A member of `this` (`<.field`) lives in the object, not in this frame: dropping the frame's
    // locals cannot free it (a value-model member is shared to the caller below, §8).
    bool retThisMember = false;
    if (auto* const rve = dynamic_cast<VariableExpr*>(retStmt->value.get()); rve != nullptr) {
        retThisMember = rve->name.rfind("<.", 0) == 0 || rve->name.rfind("this.", 0) == 0;
    }
    // A value model without heap fields is plain bytes: it cannot alias any local's heap.
    bool retPodModel = false;
    {
        auto pci = ctx.classes.find(ctx.currentFunctionReturnType);
        retPodModel = pci != ctx.classes.end() && !pci->second.isBuiltin && pci->second.type != nullptr
                      && !pci->second.hasHeapFields && !ctx.isRefcountModel(ctx.currentFunctionReturnType);
        // spec/43_0: the math value types are plain f32/i32 structs (builtin only for their methods)
        static const std::set<std::string> mathValues = {"vec2", "vec3", "vec4", "quat", "mat4", "ivec2", "ivec3"};
        if (mathValues.count(ctx.currentFunctionReturnType) != 0) { retPodModel = true; }
    }
    // spec/61 Class 4: an opaque resource handle returned as a plain local (moved out above) or a
    // call result cannot alias another local's heap.
    const bool retResourceHandle = (ctx.currentFunctionReturnType == "gl_texture" || ctx.currentFunctionReturnType == "gl_cubemap"
                              || ctx.currentFunctionReturnType == "gl_timer_query"
                              || ctx.currentFunctionReturnType == "gl_buffer" || ctx.currentFunctionReturnType == "gl_vao"
                              || ctx.currentFunctionReturnType == "process"
                              || ctx.currentFunctionReturnType == "gltf_image")
        && retStmt->value && (dynamic_cast<CallExpr*>(retStmt->value.get()) != nullptr
            || (dynamic_cast<VariableExpr*>(retStmt->value.get()) != nullptr
                && static_cast<VariableExpr*>(retStmt->value.get())->name.find_first_of(".<") == std::string::npos));
    const bool safeToCleanup = (retTy != nullptr && retTy->isVoidTy()) || retScalar || retBaseOwned || retResourceHandle
                         || (retModelAddr != nullptr) || (retContainerSlot != nullptr)
                         || retFreshOwned || retStrFieldOfOwnedModel || retProducerBorrowedString
                         || retThisMember || retPodModel
                         // a literal (static string / number) cannot alias any local heap
                         || dynamic_cast<LiteralExpr*>(retStmt->value.get()) != nullptr;
    // spec/61 §6.2 (T1): the returned value only aliases the owner's heap when the return TYPE is a
    // pointer/struct (`return x.field` handing out x's sub-heap). For a SCALAR/void return the value
    // is a copy that cannot alias — e.g. `return str_local.len` yields an i32 — so the owner must NOT
    // be exempted from cleanup, else it leaks (the deckset-editor `build_a`/`iso3` case: str_local
    // never dropped). Narrowing the exemption to alias-capable returns only ADDS drops of
    // already-owned locals (mayDrop-gated) → cannot double-free.
    const bool returnMayAliasHeap = retTy != nullptr && (retTy->isPointerTy() || retTy->isStructTy());
    auto emitReturnCleanup = [&]() {
        if (!ctx.lifetimeDropsEnabled) { return; }
        auto* bb = static_cast<llvm::BasicBlock*>(ctx.ir_gen->unwrapBlock(ctx.ir_gen->getInsertBlock()));
        if (bb == nullptr || aiml_llvm::terminator(bb) != nullptr) { return; }
        for (auto fit = ctx.cleanupStack.rbegin(); fit != ctx.cleanupStack.rend(); ++fit) {
            for (auto it = fit->rbegin(); it != fit->rend(); ++it) {
                if (returnMayAliasHeap && it->ownershipId != NoOwnership && it->ownershipId == retBaseId
                    && !retStrFieldOfOwnedModel) {
                    continue;
                }   // owner of an alias-capable returned value → exempt (would double-free).
                    // Exception (§6.2 T1): for `return owned-model-local.string-field` the field was
                    // increfed before this cleanup, so the owner is dropped FULLY here (frees siblings;
                    // the incref keeps the returned string alive across the deep-free).
                // AIML v2: a refcount MODEL decref (kind 7) is order-independent and always safe
                // (freed only at 0), so it is NOT mayDrop-gated — emit on every return path unless
                // this model is the value being returned (the retBaseId exemption above = a move).
                if (it->kind == 7) {
                    if (retModelAddr != nullptr && it->addr == retModelAddr) { continue; }  // moved-out: caller takes the ref
                    emitScopeDrop(ctx, *it);
                    continue;
                }
                if (it->kind == 10 || it->kind == 11 || it->kind == 13 || it->kind == 14 || it->kind == 15 || it->kind == 16 || it->kind == 17 || it->kind == 18 || it->kind == 19 || it->kind == 20 || it->kind == 21 || it->kind == 22 || it->kind == 23 || it->kind == 24) { emitScopeDrop(ctx, *it); continue; }   // null-safe single release
                // spec/61 §8: a parameter's own call reference (the returned container slot is moved above)
                if ((it->paramRef || it->ownedParamBox) && !(retContainerSlot != nullptr && it->addr == retContainerSlot)) { emitScopeDrop(ctx, *it); continue; }
                // spec/61 §5 (memV3): the returned container handle is MOVED to the caller → skip its
                // decref/free on the return path (kind 2 list / 3 map / 8 buffer, isListHandle).
                if (retContainerSlot != nullptr && it->addr == retContainerSlot
                    && (it->kind == 2 || it->kind == 3 || it->kind == 8)) {
                    continue;
                }
                // spec/61 §5 (memV3): a refcounted container HANDLE decref (kind 2 list / 3 map /
                // 8 buffer, isListHandle) is order-independent and safe at any refcount (frees only
                // at rc 0), exactly like the model decref above — so emit it on EVERY return path,
                // not mayDrop-gated. The v1 ownership plan doesn't always track a handle local (it
                // predates Option B), which wrongly suppressed the drop and leaked the container
                // (probe 17: map local released on block-exit but NOT on the return path). The
                // returned handle was already exempted just above. isListHandle is memV3-only, so
                // OFF/v2 (no handle drops) are byte-identical.
                if (it->isListHandle && (it->kind == 2 || it->kind == 3 || it->kind == 8)) {
                    emitScopeDrop(ctx, *it);
                    continue;
                }
                if (retPlan == nullptr || retExit == nullptr) { continue; }   // v1 drops need the ownership plan
                if (mayDrop(*retPlan, *retExit, it->ownershipId)) {
                    emitScopeDrop(ctx, *it);
                }
            }
        }
    };

    // Decorator wrapping — right-to-left, one hook per built-in.  Currently
    // only `vocab` is recognised (wraps string returns with
    // aiml_vocab_lookup).  Unknown decorator names are silently ignored so
    // adding new ones later doesn't break older functions.
    auto apply_decorators = [&](llvm::Value* raw) -> llvm::Value* {
        if (raw == nullptr) { return raw; }
        if (ctx.currentFunctionDecorators.empty()) { return raw; }
        for (auto it  = ctx.currentFunctionDecorators.rbegin();
             it != ctx.currentFunctionDecorators.rend(); ++it) {
            const std::string& dname = *it;
            if (dname == "vocab") {
                // Only wrap when the value is a string (i8*) — non-string
                // returns pass through unchanged so mixed-return functions
                // don't hit a signature mismatch.
                if (!raw->getType()->isPointerTy() ||
                    ctx.currentFunctionReturnType != "string") { continue; }
                auto* p8 = llvm::PointerType::get(ctx.context, 0);
                llvm::Function* fn = ctx.module().getFunction("aiml_vocab_lookup");
                if (fn == nullptr) { fn = llvm::Function::Create(
                    llvm::FunctionType::get(p8, {p8}, false),
                    llvm::Function::ExternalLinkage, "aiml_vocab_lookup",
                    ctx.module()); }
                raw = ctx.builder.CreateCall(fn, {raw}, "vocab_wrapped");
            }
        }
        return raw;
    };

    // Void function: always emit ret void, evaluate expression only for side effects
    if (retTy->isVoidTy()) {
        if (retStmt->value) { static_cast<void>(visitExpression(retStmt->value.get())); }
        emitReturnCleanup();   // §6/P2a: void → return value cannot alias a dropped owner
        ctx.ir_gen->createRet(nullptr);
    } else if (retContainerSlot != nullptr) {
        // spec/61 §5 (memV3): return the container HANDLE pointer. Load it from the slot, then ret.
        // An OWNED local is MOVED (its drop is exempted by cleanup). A borrowed PARAM is SHARED — the
        // caller still owns the argument, so incref before returning, else the returned handle and the
        // caller's own reference both free the rc-1 handle → double-free (the cascade `carrier:
        // list<T>` render `return carry`, test_ability_text/trig_text).
        auto* const i8p = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* const handle = ctx.builder.CreateLoad(i8p, retContainerSlot, "ret_conh");
        if (retContainerIsParam) {
            const std::string& rt = ctx.currentFunctionReturnType;
            const char* const incF = (rt.rfind("map<", 0) == 0) ? "aiml_map_handle_incref"
                : (rt == "buffer" || rt.rfind("buffer<", 0) == 0) ? "aiml_buffer_handle_incref"
                : "aiml_list_handle_incref";
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(incF, ctx.builder.getVoidTy(), {i8p}), { handle }));
        }
        emitReturnCleanup();
        ctx.ir_gen->createRet(ctx.ir_gen->wrap(handle));
    } else if (retStmt->value) {
        // spec/04_1 §3 + §7a: the declared return type types the real literals of the returned
        // expression — `return: { "/": [1.0, 3.0] }` in an f64 function divides in f64.
        llvm::Type* const savedRetLitTy = ctx.floatLitTy;
        llvm::Type* const savedRetResTy = ctx.floatResultTy;
        if (retTy != nullptr && retTy->isFloatingPointTy()) { ctx.floatLitTy = retTy; ctx.floatResultTy = retTy; }
        // spec/10: `return: [a, b]` -- the element type comes from the DECLARED return type,
        // not from the first element.  Only that way does `return: []` (empty list) work, and only that way
        // does `list<f32>` not turn into i32 from an integer.
        const std::string savedRetLitArg = ctx.listLiteralArgType;
        if (dynamic_cast<BufferLiteralExpr*>(retStmt->value.get()) != nullptr
            && (ctx.currentFunctionReturnType.rfind("list<", 0) == 0
                || ctx.currentFunctionReturnType.rfind("buffer<", 0) == 0)) {
            ctx.listLiteralArgType = ctx.currentFunctionReturnType;
        }
        {   // spec/71 §1.3: returning `{ at: [vals, i] }` as ref<M>/ptr<M> returns the element address
            const std::string& rtw = ctx.currentFunctionReturnType;
            if ((rtw.rfind("ptr<", 0) == 0 || rtw.rfind("ref<", 0) == 0) && (dynamic_cast<AtExpr*>(retStmt->value.get())) != nullptr) {
                ctx.atAddressWanted = true;
            }
        }
        // spec/78: returning `{ new: Variant }` from a `ptr<Union>` function must box the fresh
        // model (visitNewExpr keys the box off deserializeTargetType) — set it to the return type.
        std::string savedRetDTT = ctx.deserializeTargetType;
        {
            std::string ri = ctx.currentFunctionReturnType;
            if ((ri.rfind("ptr<", 0) == 0 || ri.rfind("ref<", 0) == 0 || ri.rfind("shared<", 0) == 0)
                && !ri.empty() && ri.back() == '>' && dynamic_cast<NewExpr*>(retStmt->value.get()) != nullptr) {
                std::string inner = ri.rfind("shared<", 0) == 0 ? ri.substr(7, ri.size() - 8) : ri.substr(4, ri.size() - 5);
                if (ctx.isUnionType(inner)) { ctx.deserializeTargetType = ctx.currentFunctionReturnType; }
            }
        }
        IRValue* val = visitExpression(retStmt->value.get());
        ctx.deserializeTargetType = savedRetDTT;
        ctx.atAddressWanted = false;
        ctx.listLiteralArgType = savedRetLitArg;
        ctx.floatLitTy = savedRetLitTy;
        ctx.floatResultTy = savedRetResTy;
        // An owned statement temp (e.g. a string `at` that already retained the element) is moved
        // out as-is — dup'ing it again would orphan that reference.
        const bool retWasOwnedTemp = (val != nullptr) ? inStringTempStack(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val))) : false;
        // spec/61: a returned string temp is moved to the caller → not a statement temp.
        if (val != nullptr) { consumeStringTemp(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val))); }
        // spec/61 §4/§8 (producer materialization): dup a BORROWED string returned by a `producer`
        // function so the caller adopts an INDEPENDENT owned buffer (see retProducerBorrowedString).
        // Runs BEFORE emitReturnCleanup so the fresh dup cannot alias any dropped local; the borrowed
        // source (a param) stays owned by the caller. aiml_str_dup is null/immortal-safe.
        if (retProducerBorrowedString && val != nullptr && !retWasOwnedTemp) {
            llvm::Value* const rs = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            if (rs != nullptr && rs->getType()->isPointerTy()) {
                auto* const i8pD = llvm::PointerType::get(ctx.context, 0);
                llvm::Value* const dup = ctx.builder.CreateCall(
                    ctx.getFunction("aiml_str_dup", i8pD, {i8pD}), { rs }, "producer_ret_dup");
                val = ctx.ir_gen->wrap(dup);
            }
        }
        // spec/61 §5.7/§8: returning a container FIELD/member (`return obj.field`, `return xref.field`)
        // or an at-element is a SHARE — the caller receives an owning reference (with or without
        // producer) while the source still owns it → incref the returned handle, else the caller's
        // binding and the source both free the rc-1 handle (double-free; df7). A returned owned-LOCAL
        // (retContainerSlot, move — drop consumed) and a call-result (already an owned rc) are NOT incref'd.
        if (ctx.memV3 && val != nullptr && retContainerSlot == nullptr
            && ctx.isMemV3ContainerHandle(ctx.currentFunctionReturnType)) {
            bool shareRet = false;
            if (auto* const rv = dynamic_cast<VariableExpr*>(retStmt->value.get()); rv != nullptr) {
                shareRet = (rv->name.find('.') != std::string::npos || rv->name.find('<') != std::string::npos);
            }
            else if ((dynamic_cast<AtExpr*>(retStmt->value.get())) != nullptr) { shareRet = true; } else { /* no other case */ }
            if (shareRet) {
                llvm::Value* const h = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
                if (h != nullptr) {
                    const std::string& rt = ctx.currentFunctionReturnType;
                    const char* const incF = (rt.rfind("map<", 0) == 0) ? "aiml_map_handle_incref"
                        : (rt == "buffer" || rt.rfind("buffer<", 0) == 0) ? "aiml_buffer_handle_incref"
                        : "aiml_list_handle_incref";
                    auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(incF, ctx.builder.getVoidTy(), {i8p}), { h }));
                }
            }
        }
        // spec/61 (T1b): a `return "${…}"` builds interpolation INTERMEDIATE temps (int→string
        // conversions, sub-concat accumulators) into this statement's temp frame. The returned final
        // value was just removed via consumeStringTemp; the remaining intermediates would normally be
        // decref'd by the per-statement temp loop in visitStatement — but the `createRet` below
        // TERMINATES the block, so that loop is skipped (it guards on !getTerminator()). Decref them
        // here, before the terminator, so they are not leaked (the `return <local>` form avoids this
        // because its interpolation ran in the non-terminating decl statement).
        decrefCurrentStmtTemps(ctx);
        // spec/61 §6.2 (T1): incref the returned STRING FIELD of an owned value-model local BEFORE
        // the cleanup so the owner's deep-free (now un-exempted) does not release it — net refcount
        // unchanged, sibling heap fields freed. aiml_str_incref is null/rodata/immortal-safe.
        if (retStrFieldOfOwnedModel && val != nullptr) {
            llvm::Value* const rs = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            if (rs != nullptr) {
                auto* const i8pS = llvm::PointerType::get(ctx.context, 0);
                static_cast<void>(ctx.builder.CreateCall(
                    ctx.getFunction("aiml_str_incref", ctx.builder.getVoidTy(), {i8pS}), { rs }));
            }
        }
        // §6/P2a: cleanup after the value is in an SSA register / its owner is exempted, only
        // for alias-safe return shapes; the value the branches below build then stays valid.
        // an owned statement temp is a fresh allocation — it cannot alias a local being dropped
        if (safeToCleanup || retWasOwnedTemp) { emitReturnCleanup(); }
        else if (ctx.lifetimeDropsEnabled) {
            // a parameter's call reference never aliases away the caller's container → always released;
            // so is an owned gltf_image handle block (kind 16): no returned value can alias it
            for (auto fit = ctx.cleanupStack.rbegin(); fit != ctx.cleanupStack.rend(); ++fit) {
                for (auto it = fit->rbegin(); it != fit->rend(); ++it) {
                    if (it->paramRef || it->kind == 16 || it->kind == 17 || it->kind == 18 || it->kind == 19 || it->kind == 20 || it->kind == 21 || it->kind == 22) { emitScopeDrop(ctx, *it); }
                }
            }
        } else {
            // No other case.
        }
        if (val != nullptr) {
            // Struct-by-value return (list/buffer/map): visitExpression often
            // yields an alloca-pointer to the struct (e.g. from `str.split` or
            // any builtin that fills a stack-alloc'd list).  ret needs the
            // loaded struct, not the pointer.
            llvm::Value* raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));
            if (retTy->isStructTy() && raw != nullptr && raw->getType()->isPointerTy()) {
                // `return: null` for a struct / fat-pointer return type: do NOT
                // load the struct from the null address (→ SIGSEGV).  A null
                // struct return is a zero-initialized struct (e.g. a null
                // interface fat pointer {obj=null, vtable=null}).
                if (llvm::isa<llvm::ConstantPointerNull>(raw)) {
                    ctx.ir_gen->createRet(ctx.ir_gen->wrap(
                        llvm::ConstantAggregateZero::get(retTy)));
                } else {
                    // `return: kv.get_copy(k)` — the get_copy result is a pointer
                    // into the kv decoded_cache (shallow view).  A plain struct
                    // load would return a struct whose string/list/map heap
                    // pointers ALIAS the cache slot; a later set/get_copy/evict on
                    // the same key frees them → use-after-free in the CALLER
                    // (e.g. get_raw → amat → nested play_card.set → dangling).
                    // Deep-copy into an independent temp first, exactly like the
                    // decl-site path.  See doc/issue/kv_get_mutate_set_same_key_crash.md.
                    auto ciRet = ctx.classes.find(ctx.currentFunctionReturnType);
                    const bool retDeepCopy = ctx.kvGetCopy
                                       && ciRet != ctx.classes.end()
                                       && ciRet->second.hasHeapFields
                                       && ciRet->second.serNodesVar != nullptr;
                    if (retDeepCopy) {
                        auto* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                        llvm::Value* const tmp = ctx.builder.CreateAlloca(retTy, nullptr, "retcopy");
                        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantAggregateZero::get(retTy), tmp));
                        llvm::Function* const fn = ctx.getFunction("aiml_ser_deep_copy",
                            ctx.builder.getVoidTy(),
                            {ptrTy, ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                        static_cast<void>(ctx.builder.CreateCall(fn, {
                            tmp, raw, ciRet->second.serNodesVar,
                            ctx.builder.getInt32(ciRet->second.serNodesCount)
                        }));
                        llvm::Value* const loaded = ctx.builder.CreateLoad(retTy, tmp, "ret_struct_load");
                        ctx.ir_gen->createRet(ctx.ir_gen->wrap(loaded));
                        ctx.kvGetCopy = false;
                    } else {
                    // Interface upcast on return: `return: obj` where obj is a
                    // ptr<ConcreteClass> but the function returns ptr<Interface>
                    // (fat pointer AimlFatPtr_<Iface>).  Loading a fat-pointer
                    // struct from the object's own memory yields garbage — build
                    // {obj, vtable} instead (same as the decl-site upcast).
                    llvm::Value* fat = nullptr;
                    auto* const st = llvm::cast<llvm::StructType>(retTy);
                    if (st->hasName() && st->getName().starts_with("AimlFatPtr_")) {
                        // a variable or a fresh `{ new: Concrete }` (declaredTypeOfExpr)
                        std::string srcType = declaredTypeOfExpr(retStmt->value.get());
                        // Upcast only from a concrete-class ptr; a source that is
                        // already the interface fat pointer falls through to load.
                        if (srcType.rfind("ptr<", 0) == 0 && srcType.back() == '>') {
                            std::string inner =
                                srcType.substr(4, srcType.size() - 5);
                            if (ctx.classes.count(inner) != 0) {
                                fat = buildInterfaceUpcast(raw, srcType, st);
                            }
                        }
                    }
                    if (fat != nullptr) {
                        ctx.ir_gen->createRet(ctx.ir_gen->wrap(fat));
                    } else {
                        // ── spec/61 §6.3: producer returning a value-model VIEW → DEEP COPY ──
                        // A value-model is a value type. When the returned value is a VIEW that shares
                        // a container element's inline list/map heap — `return at(zone,i)`,
                        // `return e.field`, an accessor `return zone.get(i)`, or a plain local that
                        // was filled from such a view (freshOwned=false → not Owned here) — a plain
                        // struct load hands the caller a SHALLOW copy. The caller then owns that copy
                        // and its scope-drop double-frees the element's buffer with the container's own
                        // drop (9rooms load_entry_at → att_entry → aent, freed in drive_ai_combat).
                        // Deep-copy into an independent temp so the caller owns its own heap. An OWNED
                        // producer temp / owned local (retBaseOwned, or an owns-return call) is a real
                        // move and is NOT deep-copied (that would leak the temp).
                        bool retIsView = false;
                        auto ciRetV = ctx.classes.find(ctx.currentFunctionReturnType);
                        if (ctx.lifetimeDropsEnabled && ciRetV != ctx.classes.end()
                            && ciRetV->second.hasHeapFields && ciRetV->second.serNodesVar != nullptr) {
                            Expr* const rv = retStmt->value.get();
                            if ((dynamic_cast<AtExpr*>(rv)) != nullptr) {
                                retIsView = true;                       // container[index]
                            } else if (auto* const ve = dynamic_cast<VariableExpr*>(rv); ve != nullptr) {
                                // member/field access (obj.field / <.field) shares the aggregate sub-heap.
                                // A plain local is a view only if it was flagged is_view_alias at its decl
                                // (decl-from-view, kept cheap = uncopied until it escapes HERE). This is
                                // precise — no reliance on flow facts — so owned built locals (MatchResp
                                // `out` etc.) are never falsely deep-copied+leaked.
                                if (ve->name.find('.') != std::string::npos || ve->name.find('<') != std::string::npos) {
                                    retIsView = true;
                                } else if (Symbol* const rsym = resolveVariable(ve->name); rsym != nullptr) {
                                    // a parameter, global or persistent local stays owned elsewhere → copy out
                                    if (rsym->is_view_alias || (rsym->is_param && !rsym->paramOwnsRef) || rsym->is_global
                                        || rsym->lifetime == "persistent") {
                                        retIsView = true;
                                    }
                                } else {
                                    // No other case.
                                }
                            } else if (auto* const ce = dynamic_cast<CallExpr*>(rv); ce != nullptr) {
                                const std::string& fn = ce->functionName;
                                const size_t dp = fn.rfind('.');
                                std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                                if ((sn == "at" || sn == "get" || sn == "first" || sn == "last")
                                    && !ctx.ownsReturnMatches(sn, ctx.currentFunctionReturnType)) {
                                    retIsView = true;
                                }                   // container accessor (not a producer)
                            } else {
                                // no other case
                            }
                        }
                        if (retIsView) {
                            auto* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                            llvm::Value* const tmp = ctx.builder.CreateAlloca(retTy, nullptr, "retviewcopy");
                            static_cast<void>(ctx.builder.CreateStore(llvm::ConstantAggregateZero::get(retTy), tmp));
                            llvm::Function* const fn = ctx.getFunction("aiml_ser_deep_copy",
                                ctx.builder.getVoidTy(), {ptrTy, ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                            static_cast<void>(ctx.builder.CreateCall(fn, { tmp, raw, ciRetV->second.serNodesVar,
                                                         ctx.builder.getInt32(ciRetV->second.serNodesCount) }));
                            llvm::Value* const loaded = ctx.builder.CreateLoad(retTy, tmp, "ret_view_load");
                            ctx.ir_gen->createRet(ctx.ir_gen->wrap(loaded));
                        } else {
                            llvm::Value* const loaded = ctx.builder.CreateLoad(retTy, raw, "ret_struct_load");
                            ctx.ir_gen->createRet(ctx.ir_gen->wrap(loaded));
                        }
                    }
                    }
                }
            } else {
                // AIML v2: a refcount-MODEL pointer return must hand the caller an OWNED reference.
                // A returned OWNED/shared LOCAL is a MOVE — its scope-drop is exempted (retModelAddr)
                // and its existing ref transfers, so no incref. But a returned BORROW — a parameter
                // (is_param: no owned ref, no scope-drop to move) or a view (`obj.field` / `at(...)` /
                // a non-owns-return accessor) — aliases someone else's object, so the caller would get
                // a ref it doesn't own and its decref-old would free the still-live object (the
                // CostDraft cascade `return carry`: builder returns its borrowed param, the caller's
                // `set:[carry, b_x(carry)]` decref'd the aliased old value → free → UAF, caught by
                // AIML_MODEL_TRACE). Incref the borrow so the returned reference is genuinely owned.
                if (ctx.lifetimeDropsEnabled && retTy->isPointerTy()
                    && ctx.isRefcountModel(ctx.currentFunctionReturnType) && raw != nullptr) {
                    bool retIsBorrow = false;
                    Expr* const rv = retStmt->value.get();
                    if ((dynamic_cast<AtExpr*>(rv)) != nullptr) {
                        retIsBorrow = true;
                    } else if (auto* const ve = dynamic_cast<VariableExpr*>(rv); ve != nullptr) {
                        if (ve->name.find('.') != std::string::npos || ve->name.find('<') != std::string::npos) {
                            retIsBorrow = true;
                        }                       // member/field view
                        else if (Symbol* const rsym = resolveVariable(ve->name); rsym != nullptr) {
                            // memV3: a shared<T> parameter co-owns for the call (§8) → its ref moves out
                            retIsBorrow = rsym->is_param && !(ctx.memV3 && ctx.lifetimeDropsEnabled);
                        } else {
                            // no other case
                        }
                    } else if (auto* const ce = dynamic_cast<CallExpr*>(rv); ce != nullptr) {
                        const std::string& fn = ce->functionName; const size_t dp = fn.rfind('.');
                        std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                        if ((sn == "at" || sn == "get" || sn == "first" || sn == "last")
                            && !ctx.ownsReturnMatches(sn, ctx.currentFunctionReturnType)) {
                            retIsBorrow = true;
                        }                       // container accessor (shared view)
                    } else {
                        // no other case
                    }
                    if (retIsBorrow) {
                        auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                        llvm::Value* const incObj = (raw->getType() == i8p) ? raw
                                              : ctx.builder.CreateBitCast(raw, i8p, "ret_incref_cast");
                        llvm::Function* const inc = ctx.getFunction("aiml_model_incref", ctx.builder.getVoidTy(), {i8p});
                        static_cast<void>(ctx.builder.CreateCall(inc, { incObj }));
                    }
                }
                // spec/61 §8: a by-value parameter / global / persistent value model is still owned
                // elsewhere → hand the caller an independent deep copy (it drops what it receives).
                if (ctx.lifetimeDropsEnabled && raw != nullptr && raw->getType()->isStructTy()
                    && ctx.isOwnedValueReturn(ctx.currentFunctionReturnType)) {
                    auto ciV = ctx.classes.find(ctx.currentFunctionReturnType);
                    bool borrowedSrc = false;
                    bool memberView = false;
                    if (auto* const ve = dynamic_cast<VariableExpr*>(retStmt->value.get()); ve != nullptr) {
                        if (ve->name.find('.') == std::string::npos && ve->name.find('<') == std::string::npos) {
                            if (Symbol* const rsym = resolveVariable(ve->name); rsym != nullptr) {
                                borrowedSrc = (rsym->is_param && !rsym->paramOwnsRef) || rsym->is_global
                                              || rsym->lifetime == "persistent";
                            }
                        } else {
                            memberView = true;   // <.field / obj.field: its owner keeps its references
                        }
                    }
                    // spec/61 §8: a by-value return of a member SHARES its heap fields (incref each)
                    if (memberView && ciV->second.serNodesVar != nullptr) {
                        auto* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                        llvm::Value* const tmp = ctx.createEntryAlloca(raw->getType(), "ret_member_share");
                        static_cast<void>(ctx.builder.CreateStore(raw, tmp));
                        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_retain", ctx.builder.getVoidTy(),
                            {ptrTy, ptrTy, ctx.builder.getInt32Ty()}),
                            { tmp, ciV->second.serNodesVar, ctx.builder.getInt32(ciV->second.serNodesCount) }));
                    }
                    if (borrowedSrc && ciV->second.serNodesVar != nullptr) {
                        auto* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                        llvm::Value* const src = ctx.createEntryAlloca(raw->getType(), "ret_param_src");
                        static_cast<void>(ctx.builder.CreateStore(raw, src));
                        llvm::Value* const tmp = ctx.createEntryAlloca(raw->getType(), "ret_param_copy");
                        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantAggregateZero::get(raw->getType()), tmp));
                        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_deep_copy", ctx.builder.getVoidTy(),
                            {ptrTy, ptrTy, ptrTy, ctx.builder.getInt32Ty()}),
                            { tmp, src, ciV->second.serNodesVar, ctx.builder.getInt32(ciV->second.serNodesCount) }));
                        raw = ctx.builder.CreateLoad(raw->getType(), tmp, "ret_param_val");
                    }
                }
                raw = apply_decorators(raw);
                // Scalar return coercion: an integer/float value of another width (e.g. the literal
                // `return: 0` in an i64 function) is converted to the declared return type —
                // `ret i32 0` in an i64 function is invalid IR (the wasm backend rejects it).
                if (raw != nullptr && retTy != nullptr && raw->getType() != retTy) {
                    llvm::Type* const rt = raw->getType();
                    if (rt->isIntegerTy() && retTy->isIntegerTy()) {
                        raw = ctx.builder.CreateIntCast(raw, retTy, rt->getIntegerBitWidth() != 1, "ret_icast");
                    }
                    else if (rt->isIntegerTy() && retTy->isFloatingPointTy()) {
                        raw = ctx.builder.CreateSIToFP(raw, retTy, "ret_i2f");
                    }
                    else if (rt->isFloatingPointTy() && retTy->isFloatingPointTy()) {
                        if (llvm::Constant* const c = floatLiteralIn(retStmt->value.get(), retTy); c != nullptr) { raw = c; }  // spec/04_1 §7a
                        else { raw = ctx.builder.CreateFPCast(raw, retTy, "ret_fcast"); }
                    } else {
                        // No other case.
                    }
                }
                ctx.ir_gen->createRet(ctx.ir_gen->wrap(raw));
            }
        } else {
             LOG_ERROR(ctx.fmtLoc() + "failed to evaluate the return expression of '" +
                      (ctx.currentFunctionName.empty() ? std::string("<unnamed>")
                                                       : ctx.currentFunctionName) +
                      "' — the expression produced no value (spec/07)");
             ctx.ir_gen->createRet(ctx.ir_gen->wrap(llvm::Constant::getNullValue(retTy)));
        }
    } else {
        LOG_ERROR(ctx.fmtLoc() + "Empty return statement in non-void function!");
        ctx.ir_gen->createRet(ctx.ir_gen->wrap(llvm::Constant::getNullValue(retTy)));
    }
    // Move to a dead block so code emitted after return doesn't corrupt the ret block.
    llvm::BasicBlock* const deadBB = llvm::BasicBlock::Create(ctx.context, "ret_dead", currentFunc);
    ctx.builder.SetInsertPoint(deadBB);
}
// spec/61 §7: a plain local string whose slot is codegen-managed ("null | one owned RC ref").
static bool isManagedStringLocalSym(const Symbol& s) {
    return kManagedStringLocals
        && s.typeName == "string" && !s.is_byref_arg && !s.is_global && !s.is_param
        && s.lifetime != "persistent";
}

void Compiler::consumeLocalDrop(Expr* argExpr, bool nullManagedStringSlot) {
    // spec/61 (A3): a plain local passed to push/return/store is MOVED into the target.
    // Remove its pending scope-drop so it is not freed at scope exit (the container /
    // caller / member now owns its heap via the shallow transfer).  Only plain locals —
    // members (`<.x`) and non-variable expressions are not owned-locals here.
    auto* const var = dynamic_cast<VariableExpr*>(argExpr);
    if (var == nullptr) { return; }
    const std::string& nm = var->name;
    if (nm.find('.') != std::string::npos || nm.find('<') != std::string::npos) { return; }
    auto it = ctx.symbol_table.find(nm);
    if (it == ctx.symbol_table.end() || it->second.ir_alloca_inst == nullptr) { return; }
    llvm::Value* const addr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(it->second.ir_alloca_inst));
    if (addr == nullptr) { return; }
    // spec/61 §7: a committed move of a MANAGED string local hands its owned reference to the sink.
    // Instead of ERASING the drop (which cannot express a branch-divergent move), NULL the slot at
    // runtime and KEEP the drop (null-safe): the moved-out slot's later scope-drop / decref-old is a
    // null no-op, and paths that did not move still own + free their value. Callers must invoke this
    // AFTER the moved value is captured for the sink (true for return/push/put/consuming-arg; the
    // pre-value-load member/container set-store skips this for managed strings and copies instead).
    if (ctx.lifetimeDropsEnabled && nullManagedStringSlot && isManagedStringLocalSym(it->second)) {
        if (aimlTraceSymbol(nm)) {
            emitSymbolValueTrace(ctx, "MOVE", nm, 1, it->second.typeName, addr);
        }
        // spec/61 §7: the sink (push/put/consuming-arg) captured the ORIGINAL char* just above. AIML
        // code frequently READS a string local again after handing it to a container (event-log lines,
        // mana-color keys — the old shallow-share semantics), so we must NOT null the slot. Give this
        // local its OWN independent copy (dup): the sink owns the original, the local owns the copy →
        // read-after-move stays valid, and the local's scope-drop / a later decref-old frees a DISTINCT
        // buffer (no double-free, incl. reassign-after-move). The copy is freed at scope exit.
        llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* const cur  = ctx.builder.CreateLoad(i8p, addr, "managed_move_cur");
        llvm::Function* const dup = ctx.getFunction("aiml_str_dup", i8p, {i8p});
        llvm::Value* const copy = ctx.builder.CreateCall(dup, { cur }, "managed_move_copy");
        static_cast<void>(ctx.builder.CreateStore(copy, addr));
        return;
    }
    // (nullManagedStringSlot == false: fall through to the legacy compile-time drop-erase — used at
    // the pre-value-load return site, where erase is safe because the returned value is captured
    // afterwards and its owner is exempted from the return-cleanup.)
    for (auto& frame : ctx.cleanupStack) {
        for (size_t i = 0; i < frame.size(); ) {
            if (frame[i].addr == addr) {
                if (aimlTraceSymbol(nm)) {
                    emitSymbolValueTrace(ctx, "MOVE", nm, frame[i].kind, frame[i].debugType, addr);
                }
                frame.erase(frame.begin() + static_cast<long>(i));
            }
            else { ++i; }
        }
    }
}
// spec/61: emit ONE scope-drop (model / string / list / map) at the current insert point.
// Shared by normal block exit (visitBlockStmt) and early-exit cleanup (visitRetStmt).
// AIML_TRACE_SYMBOL — is this source symbol name selected for lifetime-value tracing?
// Unset → off (zero overhead). "1"/"all" → every symbol. Else a comma-list of names.
static bool aimlTraceSymbol(const std::string& name) {
    const char* const e = getenv("AIML_TRACE_SYMBOL");
    if (e == nullptr || *e == 0 || name.empty()) { return false; }
    std::string s = e;
    if (s == "1" || s == "all" || s == "ALL") { return true; }
    size_t p = 0;
    while (p <= s.size()) {
        const size_t c = s.find(',', p);
        std::string tok = s.substr(p, c == std::string::npos ? std::string::npos : c - p);
        const size_t a = tok.find_first_not_of(" \t");
        const size_t b = tok.find_last_not_of(" \t");
        if (a != std::string::npos) { tok = tok.substr(a, b - a + 1); } else { tok.clear(); }
        if (tok == name) { return true; }
        if (c == std::string::npos) { break; }
        p = c + 1;
    }
    return false;
}

// AIML_TRACE_SYMBOL — emit a runtime printf of a symbol's VALUE at a lifetime phase (DECL/SET/
// DROP). string → its content; list/map → element count + address; model → address. Lets you
// watch a symbol's value from birth until it is dropped/cleaned up (find poison / premature free).
static void emitSymbolValueTrace(CompilerContext& ctx, const char* phase, const std::string& name,
                                 int32_t kind, const std::string& typeName, llvm::Value* addr) {
    if (addr == nullptr) { return; }
    llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
    llvm::FunctionType* const pfTy = llvm::FunctionType::get(ctx.builder.getInt32Ty(), {i8p}, /*varArg=*/true);
    llvm::FunctionCallee pf = ctx.module().getOrInsertFunction("printf", pfTy);
    std::string site = ctx.currentFunctionName + " | " + ctx.fmtLoc();
    auto declaration = ctx.traceDeclarationSites.find(addr);
    if (declaration != ctx.traceDeclarationSites.end()) { site += "decl=" + declaration->second; }
    if (std::string(phase) == "DECL") {
        bool registered = false;
        for (const auto& frame : ctx.cleanupStack) {
            for (const auto& drop : frame) { if (drop.addr == addr) { registered = true; } }
        }
        site += registered ? " cleanup=registered" : " cleanup=unregistered";
    }
    // Keep the original phase/name prefix parseable; append context to the type label.
    std::string tracedType = (typeName.empty() ? "?" : typeName) + " | " + site;
    llvm::Value* const phaseS = ctx.builder.CreateGlobalString(phase);
    llvm::Value* const nameS  = ctx.builder.CreateGlobalString(name);
    if (kind == 1) {  // string local: print the char* content (shows poison/garbage directly)
        llvm::Value* const sptr = ctx.builder.CreateLoad(i8p, addr, "trace_str");
        llvm::Value* const safe = ctx.builder.CreateSelect(ctx.builder.CreateICmpEQ(sptr,
            llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p))),
            ctx.builder.CreateGlobalString("<null>"), sptr);
        llvm::Value* const fmt = ctx.builder.CreateGlobalString("[aiml-trace] %s %s (%s) slot@%p data@%p = \"%.256s\"\n");
        static_cast<void>(ctx.builder.CreateCall(pf, { fmt, phaseS, nameS,
            ctx.builder.CreateGlobalString(tracedType), addr, sptr, safe }));
    } else if (kind == 2) {  // list: element count (struct field 0) + address
        llvm::Value* const sz = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), addr, "trace_len");
        llvm::Value* const tyS = ctx.builder.CreateGlobalString(tracedType);
        auto* const listTy = ListImpl::getListStructType(ctx);
        llvm::Value* const dataSlot = ctx.builder.CreateStructGEP(listTy, addr, 2);
        llvm::Value* const data = ctx.builder.CreateLoad(i8p, dataSlot);
        llvm::Value* const fmt = ctx.builder.CreateGlobalString("[aiml-trace] %s %s (%s) len=%d slot@%p data@%p\n");
        static_cast<void>(ctx.builder.CreateCall(pf, { fmt, phaseS, nameS, tyS, sz, addr, data }));
    } else if (kind == 4) {  // owned new-box: the alloca holds a heap pointer → load + print it
        llvm::Value* const bptr = ctx.builder.CreateLoad(i8p, addr, "trace_box");
        llvm::Value* const tyS = ctx.builder.CreateGlobalString(tracedType);
        llvm::Value* const fmt = ctx.builder.CreateGlobalString("[aiml-trace] %s %s (%s) box@%p\n");
        static_cast<void>(ctx.builder.CreateCall(pf, { fmt, phaseS, nameS, tyS, bptr }));
    } else if (kind == 5 || kind == 6) {  // interface fat-pointer: load obj slot (field 0) + print
        // kind 6 = DECL (from aimlTraceKind), kind 5 = DROP (from ScopeDrop.kind). Extract the
        // interface name from typeName ("ptr<Iface>") to GEP the fat-pointer's obj slot.
        std::string ifn = (typeName.rfind("ptr<", 0) == 0 && typeName.back() == '>')
            ? typeName.substr(4, typeName.size() - 5) : std::string();
        auto ii = ctx.interfaces.find(ifn);
        llvm::Value* objp = addr;
        if (ii != ctx.interfaces.end() && ii->second.fatPtrType != nullptr) {
            auto* const fpTy = static_cast<llvm::StructType*>(ii->second.fatPtrType);
            llvm::Value* const objField = ctx.builder.CreateStructGEP(fpTy, addr, 0, "trace_fp_obj");
            objp = ctx.builder.CreateLoad(i8p, objField, "trace_iface_obj");
        }
        llvm::Value* const tyS = ctx.builder.CreateGlobalString(tracedType);
        llvm::Value* const fmt = ctx.builder.CreateGlobalString("[aiml-trace] %s %s (%s) iface_obj@%p\n");
        static_cast<void>(ctx.builder.CreateCall(pf, { fmt, phaseS, nameS, tyS, objp }));
    } else {  // model / map / other: address (+ type)
        llvm::Value* const tyS = ctx.builder.CreateGlobalString(tracedType);
        llvm::Value* const fmt = ctx.builder.CreateGlobalString("[aiml-trace] %s %s (%s) @%p\n");
        static_cast<void>(ctx.builder.CreateCall(pf, { fmt, phaseS, nameS, tyS, addr }));
    }
}

static void traceSymbolTarget(CompilerContext& ctx, const char* phase, const std::string& target) {
    std::string path = target;
    if (path.rfind("<.", 0) == 0) { path = "this." + path.substr(2); }
    size_t dot = path.find('.');
    std::string leaf = path.substr(path.find_last_of('.') == std::string::npos ? 0 : path.find_last_of('.') + 1);
    if (!aimlTraceSymbol(target) && !aimlTraceSymbol(leaf)) { return; }
    auto it = ctx.symbol_table.find(path.substr(0, dot));
    if (it == ctx.symbol_table.end() || it->second.ir_alloca_inst == nullptr) { return; }
    llvm::Value* addr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(it->second.ir_alloca_inst));
    std::string tn = it->second.typeName;
    if (it->second.is_byref_arg) { addr = ctx.builder.CreateLoad(ctx.builder.getPtrTy(), addr); }
    while (dot != std::string::npos) {
        if (tn.rfind("ptr<", 0) == 0 || tn.rfind("ref<", 0) == 0) {
            tn = tn.substr(4, tn.size() - 5);
            addr = ctx.builder.CreateLoad(ctx.builder.getPtrTy(), addr);
        }
        auto cls = ctx.classes.find(tn);
        if (cls == ctx.classes.end() || cls->second.type == nullptr) { return; }
        const size_t next = path.find('.', dot + 1);
        auto member = cls->second.members.find(path.substr(dot + 1, next == std::string::npos ? next : next - dot - 1));
        if (member == cls->second.members.end()) { return; }
        addr = ctx.builder.CreateStructGEP(cls->second.type, addr, member->second.index);
        tn = member->second.typeName;
        dot = next;
    }
    const int32_t kind = aimlTraceKind(ctx, tn);
    if (kind >= 0) { emitSymbolValueTrace(ctx, phase, target, kind, tn, addr); }
}

static void emitScopeDrop(CompilerContext& ctx, const CompilerContext::ScopeDrop& it) {
    llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
    if (aimlTraceSymbol(it.debugName)) {       // AIML_TRACE_SYMBOL: value right before the free
        emitSymbolValueTrace(ctx, "DROP", it.debugName, it.kind, it.debugType, it.addr);
    }
    if (it.kind == 1) {
        llvm::Value* const sptr = ctx.builder.CreateLoad(i8p, it.addr, "drop_str");
        llvm::Function* const dc = ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8p});
        static_cast<void>(ctx.builder.CreateCall(dc, { sptr }));
        // spec/61 §7: a managed string slot is nulled after the drop so that a second drop on a
        // merged Live|Moved path (or a later decref-old) is a null no-op — the slot invariant holds.
        if (it.managedStringSlot) {
            static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
        }
    } else if (it.kind == 2) {
        llvm::Value* const nodesArg = (it.serNodes != nullptr)
            ? static_cast<llvm::Value*>(it.serNodes)
            : llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p));
        if (it.isListHandle) {
            // spec/61 §5 Option B (memV3): the slot holds a POINTER to a refcounted handle —
            // load it, then decref (frees data + block at rc 0). Null-safe in the runtime.
            llvm::Value* const hptr = ctx.builder.CreateLoad(i8p, it.addr, "drop_listh");
            llvm::Function* const rel = ctx.getFunction("aiml_list_handle_release", ctx.builder.getVoidTy(),
                {i8p, ctx.builder.getInt32Ty(), ctx.builder.getInt64Ty(), i8p, ctx.builder.getInt32Ty()});
            static_cast<void>(ctx.builder.CreateCall(rel, { hptr, ctx.builder.getInt32(it.elemKind),
                                          ctx.builder.getInt64(it.elemSize), nodesArg,
                                          ctx.builder.getInt32(it.serNodesCount) }));
        } else {
            llvm::Function* const lf = ctx.getFunction("aiml_list_free", ctx.builder.getVoidTy(),
                {i8p, ctx.builder.getInt32Ty(), ctx.builder.getInt64Ty(), i8p, ctx.builder.getInt32Ty()});
            static_cast<void>(ctx.builder.CreateCall(lf, { it.addr, ctx.builder.getInt32(it.elemKind),
                                         ctx.builder.getInt64(it.elemSize), nodesArg,
                                         ctx.builder.getInt32(it.serNodesCount) }));
        }
    } else if (it.kind == 3) {
        llvm::Value* const vNodes = (it.serNodes != nullptr)
            ? static_cast<llvm::Value*>(it.serNodes)
            : llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p));
        if (it.isListHandle) {
            // spec/61 §5 Option B (memV3): map handle — load the pointer, decref (frees at rc 0).
            llvm::Value* const hptr = ctx.builder.CreateLoad(i8p, it.addr, "drop_maph");
            llvm::Function* const rel = ctx.getFunction("aiml_map_handle_release", ctx.builder.getVoidTy(),
                {i8p, ctx.builder.getInt32Ty(), ctx.builder.getInt64Ty(),
                 ctx.builder.getInt32Ty(), ctx.builder.getInt64Ty(), i8p, ctx.builder.getInt32Ty()});
            static_cast<void>(ctx.builder.CreateCall(rel, { hptr,
                ctx.builder.getInt32(it.keyKind), ctx.builder.getInt64(it.keyStride),
                ctx.builder.getInt32(it.elemKind), ctx.builder.getInt64(it.elemSize),
                vNodes, ctx.builder.getInt32(it.serNodesCount) }));
        } else {
            llvm::Function* const mf = ctx.getFunction("aiml_map_free", ctx.builder.getVoidTy(),
                {i8p, ctx.builder.getInt32Ty(), ctx.builder.getInt64Ty(),
                 ctx.builder.getInt32Ty(), ctx.builder.getInt64Ty(), i8p, ctx.builder.getInt32Ty()});
            static_cast<void>(ctx.builder.CreateCall(mf, { it.addr,
                ctx.builder.getInt32(it.keyKind), ctx.builder.getInt64(it.keyStride),
                ctx.builder.getInt32(it.elemKind), ctx.builder.getInt64(it.elemSize),
                vNodes, ctx.builder.getInt32(it.serNodesCount) }));
        }
    } else if (it.kind == 4) {
        // owned new-box: the alloca holds a heap pointer (calloc'd in visitNewExpr).
        // Load it, deep-free the pointee's heap fields (if any), then free the shell.
        llvm::Value* const boxptr = ctx.builder.CreateLoad(i8p, it.addr, "drop_box");
        // spec/61 §6.2: a POD box (T has NO heap fields → serNodes == null) needs only the SHELL
        // free — skip the recursive field deep-free (round8 §4: `new` of a heap-field-less class
        // leaked its outer allocation because no drop was registered at all).
        if (it.serNodes != nullptr) {
            llvm::Function* const fn = ctx.getFunction("aiml_ser_free_decoded",
                ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
            static_cast<void>(ctx.builder.CreateCall(fn, { boxptr, it.serNodes, ctx.builder.getInt32(it.serNodesCount) }));
        }
        llvm::Function* const fr = ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p});
        static_cast<void>(ctx.builder.CreateCall(fr, { boxptr }));
    } else if (it.kind == 25) {
        // spec/78 §1: owned union box.  Load the box; if non-null, read the tag and
        // tag-dispatch the free of the active variant's model — deep-free its own heap
        // (its serNodes, recursive per spec/61 §7) then free the model shell — then free
        // the box shell.  Null the slot (single release across Live|Moved merges).
        std::string un = it.debugType;
        if ((un.rfind("ptr<", 0) == 0 || un.rfind("ref<", 0) == 0) && !un.empty() && un.back() == '>') {
            un = un.substr(4, un.size() - 5);
        } else if (un.rfind("shared<", 0) == 0 && un.back() == '>') {
            un = un.substr(7, un.size() - 8);
        } else {
            // No other case.
        }
        const CompilerContext::UnionInfo* const ui = ctx.unionInfoFor(un);
        llvm::StructType* const boxTy = ctx.getUnionBoxType();
        llvm::Value* const box = ctx.builder.CreateLoad(i8p, it.addr, "drop_union_box");
        llvm::Function* const curFn = ctx.builder.GetInsertBlock()->getParent();
        auto* const doBB   = llvm::BasicBlock::Create(ctx.context, "uniondrop.do", curFn);
        auto* const contBB = llvm::BasicBlock::Create(ctx.context, "uniondrop.cont", curFn);
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateIsNotNull(box), doBB, contBB));
        ctx.builder.SetInsertPoint(doBB);
        llvm::Value* const tagPtr = ctx.builder.CreateStructGEP(boxTy, box, 0, "union_tag_ptr");
        llvm::Value* const tag = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), tagPtr, "union_tag");
        llvm::Value* const payPtr = ctx.builder.CreateStructGEP(boxTy, box, 1, "union_payload_ptr");
        llvm::Value* const payload = ctx.builder.CreateLoad(i8p, payPtr, "union_payload");
        auto* const freeBoxBB = llvm::BasicBlock::Create(ctx.context, "uniondrop.freebox", curFn);
        if (ui != nullptr) {
            for (const auto& t : ui->types) {
                auto bit = ui->byType.find(t);
                if (bit == ui->byType.end()) { continue; }
                auto ci = ctx.classes.find(t);
                auto* const matchBB = llvm::BasicBlock::Create(ctx.context, "uniondrop.v", curFn);
                auto* const nextBB  = llvm::BasicBlock::Create(ctx.context, "uniondrop.n", curFn);
                llvm::Value* const cmp = ctx.builder.CreateICmpEQ(tag, ctx.builder.getInt32(bit->second), "union_tagcmp");
                static_cast<void>(ctx.builder.CreateCondBr(cmp, matchBB, nextBB));
                ctx.builder.SetInsertPoint(matchBB);
                if (ci != ctx.classes.end() && ci->second.serNodesVar != nullptr && ci->second.hasHeapFields) {
                    llvm::Function* const dfn = ctx.getFunction("aiml_ser_free_decoded",
                        ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
                    static_cast<void>(ctx.builder.CreateCall(dfn,
                        { payload, ci->second.serNodesVar, ctx.builder.getInt32(ci->second.serNodesCount) }));
                }
                static_cast<void>(ctx.builder.CreateBr(freeBoxBB));
                ctx.builder.SetInsertPoint(nextBB);
            }
        }
        // Unknown / unmatched tag: still free the shells (never leak the box).
        static_cast<void>(ctx.builder.CreateBr(freeBoxBB));
        ctx.builder.SetInsertPoint(freeBoxBB);
        llvm::Function* const fr = ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p});
        static_cast<void>(ctx.builder.CreateCall(fr, { payload }));   // model shell
        static_cast<void>(ctx.builder.CreateCall(fr, { box }));       // box shell
        static_cast<void>(ctx.builder.CreateStore(
            llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
        static_cast<void>(ctx.builder.CreateBr(contBB));
        ctx.builder.SetInsertPoint(contBB);
    } else if (it.kind == 5) {
        // owned interface fat-pointer box: it.addr is the AimlFatPtr_<Iface> alloca {obj, vtable}.
        // Load obj (field 0) + vtable (field 1); the vtable's TRAILING slot (index = method count)
        // is __free_<Class> (void(i8*)) for the concrete type. Dispatch it on obj → deep-free +
        // shell free of the concrete object. Mirrors interface method dispatch (ast_compiler_call).
        auto* const fpTy = static_cast<llvm::StructType*>(it.fatPtrType);
        llvm::Value* const objField  = ctx.builder.CreateStructGEP(fpTy, it.addr, 0, "fp_obj");
        llvm::Value* const vtblField = ctx.builder.CreateStructGEP(fpTy, it.addr, 1, "fp_vtbl");
        llvm::Value* const objPtr  = ctx.builder.CreateLoad(i8p, objField,  "drop_iface_obj");
        llvm::Value* const vtblPtr = ctx.builder.CreateLoad(i8p, vtblField, "drop_iface_vtbl");
        // NULL-guard: a null interface box carries {obj=null, vtable=null} (e.g. get_base's
        // `return null` for not-found / not-owner). Dispatching the vtable free slot on a null
        // vtable would deref address 0x8 → SIGSEGV. Only free when the vtable is non-null.
        auto* const nullp = llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p));
        llvm::Value* const isNull = ctx.builder.CreateICmpEQ(vtblPtr, nullp, "fp_vtbl_null");
        llvm::Function* const curFn = ctx.builder.GetInsertBlock()->getParent();
        auto* const doBB   = llvm::BasicBlock::Create(ctx.context, "ifacedrop.do", curFn);
        auto* const contBB = llvm::BasicBlock::Create(ctx.context, "ifacedrop.cont", curFn);
        static_cast<void>(ctx.builder.CreateCondBr(isNull, contBB, doBB));
        ctx.builder.SetInsertPoint(doBB);
        auto* const slotsTy = llvm::ArrayType::get(i8p, static_cast<uint64_t>(it.ifaceMethodCount) + 1);
        llvm::Value* const slotsBase = ctx.builder.CreateBitCast(vtblPtr, slotsTy->getPointerTo());
        llvm::Value* const slotPtr = ctx.builder.CreateInBoundsGEP(slotsTy, slotsBase,
            { ctx.builder.getInt32(0), ctx.builder.getInt32(it.ifaceMethodCount) }, "free_slot");
        llvm::Value* const freeFnPtr = ctx.builder.CreateLoad(i8p, slotPtr, "free_fn");
        auto* const freeTy = llvm::FunctionType::get(ctx.builder.getVoidTy(), {i8p}, false);
        static_cast<void>(ctx.builder.CreateCall(freeTy, freeFnPtr, { objPtr }));
        static_cast<void>(ctx.builder.CreateBr(contBB));
        ctx.builder.SetInsertPoint(contBB);
    } else if (it.kind == 7) {
        // AIML v2 (doc/aiml_v2_impl_plan.md P5): refcounted MODEL local — the alloca holds a %M*.
        // Load it and aiml_model_decref: at refcount 0 it deep-frees the inner heap (via the model's
        // serNodes) and frees the shell; otherwise just decrements. Order-independent, no double-free.
        llvm::Value* const objptr = ctx.builder.CreateLoad(i8p, it.addr, "drop_refmodel");
        llvm::Function* const dref = ctx.getFunction("aiml_model_decref", ctx.builder.getVoidTy(),
            {i8p, i8p, ctx.builder.getInt32Ty()});
        static_cast<void>(ctx.builder.CreateCall(dref, { objptr, it.serNodes, ctx.builder.getInt32(it.serNodesCount) }));
    } else if (it.kind == 8) {
        // spec/61 §5 Option B (memV3): buffer handle — load the pointer, decref (frees data + block
        // at rc 0). Null-safe in the runtime.
        llvm::Value* const hptr = ctx.builder.CreateLoad(i8p, it.addr, "drop_bufh");
        llvm::Function* const rel = ctx.getFunction("aiml_buffer_handle_release", ctx.builder.getVoidTy(), {i8p});
        static_cast<void>(ctx.builder.CreateCall(rel, { hptr }));
    } else if (it.kind == 9) {
        // spec/61 §5.6 (memV3): dyn_array<T> Class-4 unique buffer — load the raw i8* and free it.
        // free(NULL) is a no-op, so an earlier `.free` (which nulls the slot) makes this safe.
        llvm::Value* const rawptr = ctx.builder.CreateLoad(i8p, it.addr, "drop_dynarr");
        llvm::Function* const fr = ctx.getFunction("aiml_darr_free", ctx.builder.getVoidTy(), {i8p});   // spec/71 §6 header
        static_cast<void>(ctx.builder.CreateCall(fr, { rawptr }));
    } else if (it.kind == 11) {
        // cascade_class instance: release its own fields (the block share), then the shell; the
        // cascade rows themselves are global. Null-safe; null the slot (single release).
        llvm::Value* const shell = ctx.builder.CreateLoad(i8p, it.addr, "drop_ccshell");
        if (it.serNodes != nullptr) {
            llvm::BasicBlock* cur = ctx.builder.GetInsertBlock();
            llvm::Function* const fn = cur->getParent();
            llvm::BasicBlock* const relBB = llvm::BasicBlock::Create(ctx.context, "ccshell_rel", fn);
            llvm::BasicBlock* const doneBB = llvm::BasicBlock::Create(ctx.context, "ccshell_done", fn);
            static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateIsNotNull(shell), relBB, doneBB));
            ctx.builder.SetInsertPoint(relBB);
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                {i8p, i8p, ctx.builder.getInt32Ty()}), { shell, it.serNodes, ctx.builder.getInt32(it.serNodesCount) }));
            static_cast<void>(ctx.builder.CreateBr(doneBB));
            ctx.builder.SetInsertPoint(doneBB);
        }
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p}), { shell }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 12) {
        // spec/61 §9.3: caught exception — free the object via the record's thunk (null after a
        // rethrow), end the catch, null the slot (single release).
        llvm::Value* const rec = ctx.builder.CreateLoad(i8p, it.addr, "drop_exc");
        llvm::Function* const fn = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const relBB = llvm::BasicBlock::Create(ctx.context, "exc_rel", fn);
        llvm::BasicBlock* const freeBB = llvm::BasicBlock::Create(ctx.context, "exc_free", fn);
        llvm::BasicBlock* const endBB = llvm::BasicBlock::Create(ctx.context, "exc_end", fn);
        llvm::BasicBlock* const doneBB = llvm::BasicBlock::Create(ctx.context, "exc_done", fn);
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateIsNotNull(rec), relBB, doneBB));
        ctx.builder.SetInsertPoint(relBB);
        llvm::Value* const thunkSlot = ctx.excRecordField(rec, 1, "exc_thunk_slot");
        llvm::Value* const thunk = ctx.builder.CreateLoad(i8p, thunkSlot, "exc_thunk");
        static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateIsNotNull(thunk), freeBB, endBB));
        ctx.builder.SetInsertPoint(freeBB);
        llvm::Value* const obj = ctx.builder.CreateLoad(i8p, rec, "exc_obj");
        static_cast<void>(ctx.builder.CreateCall(llvm::FunctionType::get(ctx.builder.getVoidTy(), {i8p}, false), thunk, { obj }));
        static_cast<void>(ctx.builder.CreateBr(endBB));
        ctx.builder.SetInsertPoint(endBB);
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("__cxa_end_catch", ctx.builder.getVoidTy(), {}), {}));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
        static_cast<void>(ctx.builder.CreateBr(doneBB));
        ctx.builder.SetInsertPoint(doneBB);
    } else if (it.kind == 13) {
        // spec/61 Class 4 / spec/60 §3: owned yaml_doc — aiml_yaml_free is null-safe; null the slot.
        llvm::Value* const doc = ctx.builder.CreateLoad(i8p, it.addr, "drop_yamldoc");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_yaml_free", ctx.builder.getVoidTy(), {i8p}), { doc }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 24) {
        // spec/61 Class 4 / spec/76 §1.2: owned json_doc — aiml_json_free is null-safe; null the slot.
        llvm::Value* const doc = ctx.builder.CreateLoad(i8p, it.addr, "drop_jsondoc");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_json_free", ctx.builder.getVoidTy(), {i8p}), { doc }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 16) {
        // spec/61 Class 4 gltf_image (spec/43_1 §6): free the handle block; null-safe; null the slot.
        llvm::Value* const img = ctx.builder.CreateLoad(i8p, it.addr, "drop_gltf_image");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_gltf_image_release", ctx.builder.getVoidTy(), {i8p}), { img }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 22) {
        // spec/23 §5.2 / spec/61 Class 4: owned process handle — release (pipes, handle); null the slot.
        llvm::Value* const proc = ctx.builder.CreateLoad(i8p, it.addr, "drop_process");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_process_release", ctx.builder.getVoidTy(), {i8p}), { proc }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 20 || it.kind == 21) {
        llvm::Value* const handle = ctx.builder.CreateLoad(i8p, it.addr, "drop_gl_resource");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(it.kind == 20 ? "aiml_gl_buffer_delete" : "aiml_gl_vao_delete",
            ctx.builder.getVoidTy(), {i8p}), {handle}));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(ctx.builder.getPtrTy()), it.addr));
    } else if (it.kind == 19) {
        // spec/43_5 §9: owned gl_timer_query — release (ends an active query); null the slot.
        llvm::Value* const query = ctx.builder.CreateLoad(i8p, it.addr, "drop_gl_timer_query");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_gl_timer_query_release", ctx.builder.getVoidTy(), {i8p}), { query }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 18) {
        // spec/43_5 §5: owned gl_cubemap — delete (null-safe); null the slot.
        llvm::Value* const cube = ctx.builder.CreateLoad(i8p, it.addr, "drop_gl_cubemap");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_gl_cubemap_release", ctx.builder.getVoidTy(), {i8p}), { cube }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 17) {
        // spec/43_2 §5.5: owned gl_texture — delete (null-safe; views/runtime-held handled); null the slot.
        llvm::Value* const tex = ctx.builder.CreateLoad(i8p, it.addr, "drop_gl_texture");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_gl_texture_release", ctx.builder.getVoidTy(), {i8p}), { tex }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 23) {
        // spec/69 hashmap: release the refcounted table (null-safe); null the slot (single release).
        llvm::Value* const h = ctx.builder.CreateLoad(i8p, it.addr, "drop_hashmap");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_hashmap_release", ctx.builder.getVoidTy(), {i8p}), { h }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 14 || it.kind == 15) {
        // spec/61 Class 4 thread_handle (detach if unjoined + free) / Class 5 chan (atomic release);
        // both null-safe; null the slot (single release).
        llvm::Value* const h = ctx.builder.CreateLoad(i8p, it.addr, "drop_res");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(it.kind == 14 ? "aiml_thread_handle_drop" : "aiml_chan_release",
            ctx.builder.getVoidTy(), {i8p}), { h }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else if (it.kind == 10) {
        // spec/61 class 4: iterator<T> — aiml_iter_free is null-safe; null the slot (single release).
        llvm::Value* const itp = ctx.builder.CreateLoad(i8p, it.addr, "drop_iter");
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_iter_free", ctx.builder.getVoidTy(), {i8p}), { itp }));
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), it.addr));
    } else {
        llvm::Function* const fn = ctx.getFunction("aiml_ser_free_decoded",
            ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
        static_cast<void>(ctx.builder.CreateCall(fn, { it.addr, it.serNodes, ctx.builder.getInt32(it.serNodesCount) }));
    }
}
// spec/61 §9.3: drops released on every exit regardless of the ownership plan (order-independent).
static bool unconditionalDrop(const CompilerContext::ScopeDrop& d) {
    return d.paramRef || d.ownedParamBox || d.kind == 7 || d.kind == 13 || d.kind == 14 || d.kind == 15 || d.kind == 16 || d.kind == 17 || d.kind == 18 || d.kind == 19 || d.kind == 20 || d.kind == 21 || d.kind == 22 || d.kind == 23 || d.kind == 24 || d.kind == 10 || d.kind == 11 || d.kind == 12
        || (d.isListHandle && (d.kind == 2 || d.kind == 3 || d.kind == 8));
}

static bool unwindCleanupEnabled(CompilerContext& ctx) {
    static const bool envOff = [] { const char* e = std::getenv("AIML_UNWIND"); return e != nullptr && std::string(e) == "0"; }();
    return !envOff && !llvm::Triple(ctx.module().getTargetTriple()).isWasm();
}

// spec/61 §9.3: unwind destination for a call/throw at the current point — a landing pad that
// releases the locals bound so far (up to the enclosing try) and then enters that try's catch or
// resumes unwinding. nullptr → a plain call (nothing to release, no handler).
llvm::BasicBlock* Compiler::unwindDest(bool userCallee) { return aimlUnwindDest(ctx, userCallee); }

llvm::BasicBlock* aimlUnwindDest(CompilerContext& ctx, bool userCallee) {
    const bool inTry = !ctx.tryStack.empty();
    const bool enabled = unwindCleanupEnabled(ctx);
    llvm::BasicBlock* ret_val{};
    if (!inTry && (!userCallee || !enabled || !ctx.lifetimeDropsEnabled)) {
        ret_val = nullptr;
    } else {
        std::vector<const CompilerContext::ScopeDrop*> drops;
        const size_t base = inTry ? ctx.tryStack.back().frameBase : 0;
        if (enabled && ctx.lifetimeDropsEnabled) {
            const std::set<llvm::Value*>* const snap = ctx.stmtDropSnapshot.empty() ? nullptr : &ctx.stmtDropSnapshot.back();
            const FlowState* st = nullptr;
            if (ctx.ownershipPlan != nullptr && !ctx.stmtStack.empty()) {
                auto se = ctx.ownershipPlan->stmtEntry.find(ctx.stmtStack.back());
                if (se != ctx.ownershipPlan->stmtEntry.end()) { st = &se->second; }
            }
            for (size_t f = ctx.cleanupStack.size(); f-- > base;) {
                for (auto it = ctx.cleanupStack[f].rbegin(); it != ctx.cleanupStack[f].rend(); ++it) {
                    if (snap != nullptr && snap->count(it->addr) == 0) { continue; }
                    if (!unconditionalDrop(*it)
                        && !(ctx.ownershipPlan != nullptr && st != nullptr && mayDrop(*ctx.ownershipPlan, *st, it->ownershipId))) {
                        continue;
                    }
                    drops.push_back(&*it);
                }
            }
        }
        // Statement temporaries are created AFTER the local snapshot. Their reset slots
        // dominate each invoke, including a throw while evaluating a subsequent argument.
        std::vector<const CompilerContext::StatementTemp*> temps;
        if (enabled && ctx.lifetimeDropsEnabled) {
            const size_t tempBase = inTry ? ctx.tryStack.back().tempFrameBase : 0;
            for (size_t i = ctx.statementTemps.size(); i-- > tempBase;) {
                const auto& frame = ctx.statementTemps[i];
                if (frame.function != ctx.builder.GetInsertBlock()->getParent()) { continue; }
                for (auto it = frame.temps.rbegin(); it != frame.temps.rend(); ++it) { temps.push_back(&*it); }
            }
        }
        if (!inTry && drops.empty() && temps.empty()) {
            ret_val = nullptr;
        } else {
            llvm::Function* fn = ctx.builder.GetInsertBlock()->getParent();
            std::string key = std::to_string(reinterpret_cast<uintptr_t>(fn)) + "|"
                + std::to_string(inTry ? reinterpret_cast<uintptr_t>(ctx.tryStack.back().dispatch) : 0);
            for (auto* d : drops) { key += "|" + std::to_string(reinterpret_cast<uintptr_t>(d->addr)) + ":" + std::to_string(d->kind); }
            for (auto* temp : temps) {
                key += "|temp:" + std::to_string(reinterpret_cast<uintptr_t>(temp->drop.addr)) + ":" + std::to_string(temp->drop.kind);
            }
            auto hit = ctx.unwindPadCache.find(key);
            if (hit != ctx.unwindPadCache.end()) {
                ret_val = hit->second;
            } else {
                if (!fn->hasPersonalityFn()) {
                    fn->setPersonalityFn(llvm::cast<llvm::Constant>(ctx.getPersonalityFunction().getCallee()));
                }
                llvm::IRBuilderBase::InsertPointGuard guard(ctx.builder);
                llvm::BasicBlock* const pad = llvm::BasicBlock::Create(ctx.context, "unwind_pad", fn);
                ctx.builder.SetInsertPoint(pad);
                llvm::PointerType* const ptrTy = llvm::PointerType::getUnqual(ctx.context);
                llvm::StructType* const lpTy = llvm::StructType::get(ctx.context, {ptrTy, ctx.builder.getInt32Ty()});
                llvm::LandingPadInst* lp = ctx.builder.CreateLandingPad(lpTy, 1, "unwind_lp");
                if (inTry) { lp->addClause(llvm::ConstantPointerNull::get(ptrTy)); }
                else { lp->setCleanup(true); }
                for (auto* temp : temps) {
                    emitScopeDrop(ctx, temp->drop);
                    resetTemp(ctx, *temp);
                }
                for (auto* d : drops) { emitScopeDrop(ctx, *d); }
                if (inTry) {
                    static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateExtractValue(lp, 0, "exc_ptr"), ctx.tryStack.back().excSlot));
                    static_cast<void>(ctx.builder.CreateBr(ctx.tryStack.back().dispatch));
                } else {
                    static_cast<void>(ctx.builder.CreateResume(lp));
                }
                ctx.unwindPadCache[key] = pad;
                ret_val = pad;
            }
        }
    }
    return ret_val;
}

void Compiler::visitBlockStmt(BlockStmt* block) {
    auto savedSymbols = ctx.symbol_table;
    ctx.cleanupStack.emplace_back();            // spec/61: per-block cleanup frame
    // spec/61 §3.1: seed staged consumed-parameter drops into THIS frame (the function
    // body — visitFunction stages them immediately before this call, so only the body
    // block receives them; nested blocks see the now-empty staging vector).
    if (!ctx.pendingParamDrops.empty()) {
        auto& frame = ctx.cleanupStack.back();
        frame.insert(frame.end(), ctx.pendingParamDrops.begin(), ctx.pendingParamDrops.end());
        ctx.pendingParamDrops.clear();
    }
    for (const auto& stmt : block->statements) {
        visitStatement(stmt.get());
    }
    // spec/61 (A2): drop owned value-locals declared in this block, in reverse decl
    // order, at NORMAL block exit — only if this basic block is not already terminated
    // (a return/break left on this path; those exits get their own cleanup in a later
    // step, so skipping here is a residual leak on that path, never a double-free).
    {
        auto* const bb = static_cast<llvm::BasicBlock*>(ctx.ir_gen->unwrapBlock(ctx.ir_gen->getInsertBlock()));
        if (bb != nullptr && aiml_llvm::terminator(bb) == nullptr && ctx.lifetimeDropsEnabled) {
            auto& frame = ctx.cleanupStack.back();
            // spec/61 §4/§9.2: gate each registered drop through the ownership plan's exit facts.
            // A drop fires only for a provably-owned, un-rebound slot (mayDrop). If there is no
            // plan (e.g. module init) or the analyzer did not record this block, fall back to the
            // pre-plan behaviour (emit as registered) — never worse than before for that context.
            const OwnershipPlan* const plan = ctx.ownershipPlan;
            const FlowState* exit = nullptr;
            if (plan != nullptr) {
                auto pe = plan->normalExits.find(block);
                if (pe != plan->normalExits.end()) { exit = &pe->second; }
            }
            for (auto it = frame.rbegin(); it != frame.rend(); ++it) {
                // AIML v2: refcount MODEL decref (kind 7) is always safe → never suppressed. The same
                // holds for every order-independent release the return path emits unconditionally
                // (container handles etc., unconditionalDrop): a handle local re-bound to a producer
                // result is not tracked as owned by the plan, yet owns the new handle.
                if (!unconditionalDrop(*it) && plan != nullptr && exit != nullptr && it->ownershipId != NoOwnership
                    && !mayDrop(*plan, *exit, it->ownershipId)) {
                    continue;
                }   // not provably owned at this exit → suppress (leak, never UAF)
                emitScopeDrop(ctx, *it);
            }
        }
    }
    ctx.cleanupStack.pop_back();
    ctx.symbol_table = savedSymbols;
}
// A condition is true when non-zero: bool (i8), any integer width, float, or non-null pointer.
static IRValue* conditionToI1(CompilerContext& ctx, IRValue* cond, const char* name) {
    llvm::Value* const v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(cond));
    llvm::Type* const ty = v->getType();
    IRValue* ret_val{};
    if (ty->isIntegerTy(1)) {
        ret_val = cond;
    } else {
        if (ty->isIntegerTy()) {
            ret_val = ctx.ir_gen->wrap(ctx.builder.CreateICmpNE(v, llvm::ConstantInt::get(ty, 0), name));
        } else {
            if (ty->isFloatingPointTy()) {
                ret_val = ctx.ir_gen->wrap(ctx.builder.CreateFCmpUNE(v, llvm::ConstantFP::get(ty, 0.0), name));
            } else {
                if (ty->isPointerTy()) {
                    ret_val = ctx.ir_gen->wrap(ctx.builder.CreateIsNotNull(v, name));
                } else {
                    ret_val = ctx.ir_gen->createICmpNE(cond, ctx.ir_gen->getInt32(0), name);
                }
            }
        }
    }
    return ret_val;
}

void Compiler::visitIfStmt(IfStmt* ifStmt) {
    if (!ifStmt->condition) {   // spec/05: never drop the statement silently
        LOG_ERROR(ctx.fmtLoc(ifStmt->sourceNode, ifStmt->sourceLine, ifStmt->sourceColumn) +
                  "`if:` without a condition (spec/05)");
        return;
    }
    
    IRValue* condVal = visitExpression(ifStmt->condition.get());
    if (condVal == nullptr) {   // spec/05: never drop the statement silently
        LOG_ERROR(ctx.fmtLoc(ifStmt->condition->sourceNode) +
                  "the condition of `if:` yields no value — a dictionary or an unknown operator? (spec/05)");
        return;
    }
    
    condVal = conditionToI1(ctx, condVal, "to_bool");
    // spec/61 (T1c): free the condition's owned-string temps before branching (the boolean is already
    // computed), so a terminating then/else branch cannot leak them (CardArtCache `if has_texture(
    // "@art:${hsh}") return 1` leaked the concat every cache-hit frame).
    decrefCurrentStmtTemps(ctx);

    IRBlock* const thenBB = ctx.ir_gen->createBasicBlock("if_then");
    IRBlock* mergeBB = nullptr;
    IRBlock* elseBB = nullptr;
    
    if (ifStmt->elseBranch) {
        elseBB = ctx.ir_gen->createBasicBlock("if_else");
    }
    mergeBB = ctx.ir_gen->createBasicBlock("if_merge");
    
    ctx.ir_gen->createCondBr(condVal, thenBB, ifStmt->elseBranch ? elseBB : mergeBB);
    
    // spec/78 F78-6a (1a): if the condition is `{ call: [x.is, T] }` and x is a union, x narrows
    // to T for the then-branch — a guarded `{ cast: [x, T] }` becomes legal there (checked in
    // visitCast).  Flow-insensitive and local: push the (x, T) pair, compile the branch, pop.
    bool pushedNarrow = false;
    if (auto* const ce = dynamic_cast<CallExpr*>(ifStmt->condition.get()); ce != nullptr) {
        const size_t dp = ce->functionName.rfind('.');
        if (dp != std::string::npos && ce->functionName.substr(dp + 1) == "is" && ce->args.size() == 1) {
            const std::string recv = ce->functionName.substr(0, dp);
            Symbol* const s = resolveVariable(recv);
            if (s != nullptr) {
                std::string inner = s->typeName;
                if ((inner.rfind("ptr<", 0) == 0 || inner.rfind("ref<", 0) == 0) && !inner.empty() && inner.back() == '>') {
                    inner = inner.substr(4, inner.size() - 5);
                } else if (inner.rfind("shared<", 0) == 0 && inner.back() == '>') {
                    inner = inner.substr(7, inner.size() - 8);
                } else {
                    // No other case.
                }
                if (ctx.isUnionType(inner)) {
                    if (auto* const tv = dynamic_cast<VariableExpr*>(ce->args[0].get()); tv != nullptr) {
                        ctx.unionNarrowings.emplace_back(recv, tv->name);
                        pushedNarrow = true;
                    }
                }
            }
        }
    }

    // THEN branch
    ctx.ir_gen->setInsertPoint(thenBB);
    if (ifStmt->thenBranch) {
        visitBlockStmt(ifStmt->thenBranch.get());
    }
    if (pushedNarrow) { ctx.unionNarrowings.pop_back(); }
    {
        auto* const bb = static_cast<llvm::BasicBlock*>(ctx.ir_gen->unwrapBlock(ctx.ir_gen->getInsertBlock()));
        if (aiml_llvm::terminator(bb) == nullptr) { ctx.ir_gen->createBr(mergeBB); }
    }

    // ELSE branch
    if (ifStmt->elseBranch) {
        ctx.ir_gen->setInsertPoint(elseBB);
        visitBlockStmt(ifStmt->elseBranch.get());
        auto* const bb = static_cast<llvm::BasicBlock*>(ctx.ir_gen->unwrapBlock(ctx.ir_gen->getInsertBlock()));
        if (aiml_llvm::terminator(bb) == nullptr) { ctx.ir_gen->createBr(mergeBB); }
    }

    // MERGE block
    ctx.ir_gen->setInsertPoint(mergeBB);
}
void Compiler::visitWhileStmt(WhileStmt* whileStmt) {
    if (!whileStmt->condition) {   // spec/05: never drop the statement silently
        LOG_ERROR(ctx.fmtLoc(whileStmt->sourceNode, whileStmt->sourceLine, whileStmt->sourceColumn) +
                  "`while:` without a condition (spec/05)");
        return;
    }
    
    IRBlock* const loopBB = ctx.ir_gen->createBasicBlock("while_loop");
    IRBlock* const bodyBB = ctx.ir_gen->createBasicBlock("while_body");
    IRBlock* const endBB = ctx.ir_gen->createBasicBlock("while_end");
    
    // Jump to loop check
    ctx.ir_gen->createBr(loopBB);
    
    // Loop Check
    ctx.ir_gen->setInsertPoint(loopBB);
    addTempResetPoint(ctx);
    IRValue* condVal = visitExpression(whileStmt->condition.get());
    if (condVal == nullptr) {   // spec/05: never drop the loop silently
        LOG_ERROR(ctx.fmtLoc(whileStmt->condition->sourceNode) +
                  "the condition of `while:` yields no value — a dictionary or an unknown operator? (spec/05)");
        return;
    }
    
    condVal = conditionToI1(ctx, condVal, "while_cond_bool");
    // spec/61 (T1c): free the while-condition's owned-string temps each iteration (evaluated here in
    // loopBB), before entering the body/exit — a condition interpolation temp would otherwise leak
    // once per iteration, and the per-statement decref (after the loop) would only see the last value.
    decrefCurrentStmtTemps(ctx);

    ctx.ir_gen->createCondBr(condVal, bodyBB, endBB);
    
    // Body Block
    ctx.ir_gen->setInsertPoint(bodyBB);
    if (whileStmt->body) {
        visitBlockStmt(whileStmt->body.get());
    }
    {
        auto* const bb = static_cast<llvm::BasicBlock*>(ctx.ir_gen->unwrapBlock(ctx.ir_gen->getInsertBlock()));
        if (aiml_llvm::terminator(bb) == nullptr) { ctx.ir_gen->createBr(loopBB); }
    }
    
    // End Block
    ctx.ir_gen->setInsertPoint(endBB);
}
void Compiler::visitTry(TryStmt* tryStmt) {
    if (!tryStmt->tryBlock) {
        LOG_ERROR(ctx.fmtLoc() + "AST Error: Try statement is missing a body. The try block will not execute.");
        return;
    }
    llvm::Function* func = ctx.builder.GetInsertBlock()->getParent();
    if (!func->hasPersonalityFn()) {
        func->setPersonalityFn(llvm::cast<llvm::Constant>(ctx.getPersonalityFunction().getCallee()));
    }
    llvm::PointerType* const ptrTy = llvm::PointerType::getUnqual(ctx.context);
    llvm::BasicBlock* const tryBlock = llvm::BasicBlock::Create(ctx.context, "try_block", func);
    llvm::BasicBlock* const catchBlock = llvm::BasicBlock::Create(ctx.context, "catch_block", func);
    llvm::BasicBlock* const contBlock = llvm::BasicBlock::Create(ctx.context, "try_cont", func);
    llvm::AllocaInst* const excSlot = ctx.createEntryAlloca(ptrTy, "try_exc");

    static_cast<void>(ctx.builder.CreateBr(tryBlock));
    ctx.builder.SetInsertPoint(tryBlock);
    // spec/22: every call inside the try is an invoke (unwindDest → pad → catchBlock).
    // spec/61 §9.3: the pads release the try-body locals bound so far before entering the catch.
    llvm::BasicBlock* const oldCatch = ctx.catchBlock;
    ctx.catchBlock = catchBlock;
    ctx.tryStack.push_back({catchBlock, excSlot, ctx.cleanupStack.size(), ctx.statementTemps.size()});
    visitBlockStmt(tryStmt->tryBlock.get());
    if (aiml_llvm::terminator(ctx.builder.GetInsertBlock()) == nullptr) {
        static_cast<void>(ctx.builder.CreateBr(contBlock));
    }
    ctx.tryStack.pop_back();
    ctx.catchBlock = oldCatch;

    ctx.builder.SetInsertPoint(catchBlock);
    llvm::Value* const excPtr = ctx.builder.CreateLoad(ptrTy, excSlot, "exc_ptr");
    llvm::Value* const rawExc = ctx.builder.CreateCall(ctx.getFunction("__cxa_begin_catch", ptrTy, {ptrTy}), {excPtr}, "raw_exc");
    // spec/61 §9.3: the catch owns the exception object — kind-12 drop on every exit of the handler.
    llvm::AllocaInst* const recSlot = ctx.createEntryAlloca(ptrTy, "caught_exc");
    static_cast<void>(ctx.builder.CreateStore(rawExc, recSlot));
    ctx.cleanupStack.emplace_back();
    {
        CompilerContext::ScopeDrop sd;
        sd.addr = recSlot;
        sd.kind = 12;
        sd.debugName = tryStmt->catches.empty() ? std::string() : tryStmt->catches.front().var;
        ctx.cleanupStack.back().push_back(sd);
    }
    // spec/22: the branches are checked in WRITTEN order; the first one whose
    // type the thrown one satisfies wins (same type or descendant).  If
    // none matches, the exception propagates as if this `try` did not exist.
    llvm::Value* const typeTag = ctx.builder.CreateLoad(
        ptrTy, ctx.excRecordField(rawExc, 2, "exc_tag_slot"), "exc_type_tag");
    llvm::Value* const nullTag = llvm::ConstantPointerNull::get(ptrTy);

    // "this type and everything that inherits from it" — statically from the class table.
    auto matchingNames = [&](const std::string& base) {
        std::set<std::string> out;
        if (base.empty()) { return out; }
        out.insert(base);
        for (const auto& kv : ctx.classes) {
            std::string cur = kv.second.parentName;
            for (int32_t guard = 0; !cur.empty() && guard < 32; ++guard) {
                if (cur == base) { out.insert(kv.first); break; }
                auto it = ctx.classes.find(cur);
                if (it == ctx.classes.end()) { break; }
                cur = it->second.parentName;
            }
        }
        return out;
    };

    llvm::Function* const strcmpFn = ctx.getFunction("strcmp", ctx.builder.getInt32Ty(), {ptrTy, ptrTy});
    for (const auto& clause : tryStmt->catches) {
        llvm::BasicBlock* const handler  = llvm::BasicBlock::Create(ctx.context, "catch_run", func);
        llvm::BasicBlock* const nextTest = llvm::BasicBlock::Create(ctx.context, "catch_test", func);
        if (clause.type.empty()) {
            static_cast<void>(ctx.builder.CreateBr(handler));                  // branch without a type catches everything
        } else {
            // A throw without a tag (foreign path) must not vanish: it takes the branch.
            llvm::BasicBlock* const cmpBB = llvm::BasicBlock::Create(ctx.context, "catch_cmp", func);
            static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpEQ(typeTag, nullTag, "exc_tag_missing"),
                                     handler, cmpBB));
            ctx.builder.SetInsertPoint(cmpBB);
            std::vector<std::string> names;
            for (const auto& n : matchingNames(clause.type)) { names.push_back(n); }
            for (size_t k = 0; k < names.size(); ++k) {
                llvm::Value* const lit = ctx.builder.CreateGlobalString(names[k], "catch_type_name");
                llvm::Value* const same = ctx.builder.CreateICmpEQ(
                    ctx.builder.CreateCall(strcmpFn, {typeTag, lit}, "exc_tag_cmp"),
                    ctx.builder.getInt32(0), "exc_tag_same");
                llvm::BasicBlock* const more = (k + 1 < names.size())
                    ? llvm::BasicBlock::Create(ctx.context, "catch_cmp", func) : nextTest;
                static_cast<void>(ctx.builder.CreateCondBr(same, handler, more));
                ctx.builder.SetInsertPoint(more);
            }
        }

        ctx.builder.SetInsertPoint(handler);
        if (clause.body) {
            if (!clause.var.empty()) {
                llvm::Value* const userExc = ctx.builder.CreateLoad(ptrTy, rawExc, "actual_exc_ptr");
                IRType* const targetTy = ctx.ir_gen->wrapType(ptrTy);
                IRValue* const alloca = ctx.ir_gen->createAlloca(targetTy, clause.var);
                static_cast<void>(ctx.builder.CreateStore(userExc, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(alloca))));
                Symbol sym;
                sym.ir_alloca_inst = alloca;
                sym.ir_type = ctx.ir_gen->getPointerTy();
                sym.ir_element_type = targetTy;
                sym.typeName = clause.type;
                sym.excRecordSlot = recSlot;
                ctx.symbol_table[clause.var] = sym;
            }
            visitBlockStmt(clause.body.get());
        }
        if (aiml_llvm::terminator(ctx.builder.GetInsertBlock()) == nullptr) {
            emitScopeDrop(ctx, ctx.cleanupStack.back().front());
            static_cast<void>(ctx.builder.CreateBr(contBlock));
        }
        ctx.builder.SetInsertPoint(nextTest);
    }

    // No branch matches: pass it on.  The object travels along, so NO drop here.
    {
        llvm::Function* const rethrowFn = ctx.getFunction("__cxa_rethrow", ctx.builder.getVoidTy(), {});
        if (llvm::BasicBlock* const ud = unwindDest(true); ud != nullptr) {
            llvm::BasicBlock* const gone = llvm::BasicBlock::Create(ctx.context, "rethrow_unreachable", func);
            static_cast<void>(ctx.builder.CreateInvoke(rethrowFn, gone, ud, {}));
            ctx.builder.SetInsertPoint(gone);
        } else {
            static_cast<void>(ctx.builder.CreateCall(rethrowFn, {}));
        }
        static_cast<void>(ctx.builder.CreateUnreachable());
    }
    ctx.cleanupStack.pop_back();
    ctx.builder.SetInsertPoint(contBlock);
}
// spec/61 §9.3: per-class release of a thrown object (stored in the exception record).
llvm::Function* Compiler::excFreeThunk(const std::string& cls) {
    auto ci = ctx.classes.find(cls);
    if (cls.empty() || ci == ctx.classes.end() || ci->second.type == nullptr) { return nullptr; }
    std::string name = "__aiml_exc_free_" + cls;
    if (llvm::Function* const f = ctx.module().getFunction(name); f != nullptr) { return f; }
    llvm::PointerType* const i8p = llvm::PointerType::getUnqual(ctx.context);
    llvm::Function* const f = llvm::Function::Create(llvm::FunctionType::get(ctx.builder.getVoidTy(), {i8p}, false),
        llvm::Function::InternalLinkage, name, ctx.module());
    llvm::IRBuilderBase::InsertPointGuard guard(ctx.builder);
    ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "entry", f));
    llvm::Value* const obj = f->getArg(0);
    llvm::Type* const i32 = ctx.builder.getInt32Ty();
    llvm::Value* const nodes = ci->second.serNodesVar != nullptr ? static_cast<llvm::Value*>(ci->second.serNodesVar)
                                                : llvm::ConstantPointerNull::get(i8p);
    llvm::Value* const n = ctx.builder.getInt32(ci->second.serNodesCount);
    if (ctx.isRefcountModel(cls)) {
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_model_decref", ctx.builder.getVoidTy(), {i8p, i8p, i32}), {obj, nodes, n}));
    } else {
        if (ci->second.serNodesVar != nullptr) {
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(), {i8p, i8p, i32}), {obj, nodes, n}));
        } else {
            for (auto& [mname, mem] : ci->second.members) {
                if (mem.typeName == "string") {
                    llvm::Value* const fp = ctx.builder.CreateStructGEP(ci->second.type, obj, mem.index);
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8p}),
                                           {ctx.builder.CreateLoad(i8p, fp)}));
                }
            }
        }
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p}), {obj}));
    }
    static_cast<void>(ctx.builder.CreateRetVoid());
    return f;
}

void Compiler::visitThrow(ThrowStmt* throwStmt) {
    if (!throwStmt->value) { return; }
    llvm::PointerType* const ptrTy = llvm::PointerType::getUnqual(ctx.context);
    // spec/61 §9.3: the thrown value moves into the exception; rethrowing a catch var moves it on.
    std::string excClass;
    llvm::AllocaInst* rethrowRec = nullptr;
    VariableExpr* thrownLocal = nullptr;
    if (auto* const ne = dynamic_cast<NewExpr*>(throwStmt->value.get()); ne != nullptr) {
        excClass = ne->typeName;
    } else if (auto* const ve = dynamic_cast<VariableExpr*>(throwStmt->value.get()); ve != nullptr) {
        if (ve->name.find('.') == std::string::npos && ve->name.find('<') == std::string::npos) {
            if (Symbol* const vs = resolveVariable(ve->name); vs != nullptr) {
                if (vs->excRecordSlot != nullptr) { rethrowRec = vs->excRecordSlot; }
                else {
                    excClass = vs->typeName;
                    if (excClass.rfind("ptr<", 0) == 0 && excClass.back() == '>') { excClass = excClass.substr(4, excClass.size() - 5); }
                    thrownLocal = ve;
                }
            }
        }
    } else {
        // No other case.
    }

    IRValue* const excVal = visitExpression(throwStmt->value.get());
    if (excVal == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "throw expects { new: <ExceptionClass>, message: ... } (spec/22)");
        return;
    }
    llvm::Value* const rawObj = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(excVal));
    if (thrownLocal != nullptr) { consumeLocalDrop(thrownLocal); }

    // Record {object, free thunk, type tag}; offsets from the data layout (context.h),
    // so that wasm32 with its 4-byte pointers does not write into nothing.
    llvm::Value* const excAlloc = ctx.builder.CreateCall(
        ctx.getFunction("__cxa_allocate_exception", ptrTy, {ctx.getSizeType()}),
        {ctx.getSizeConst(ctx.getExcRecordSize())}, "exc_alloc");
    static_cast<void>(ctx.builder.CreateStore(rawObj, ctx.excRecordField(excAlloc, 0, "exc_obj_slot")));
    llvm::Value* thunk = nullptr;
    if (rethrowRec != nullptr) {
        llvm::Value* const rec = ctx.builder.CreateLoad(ptrTy, rethrowRec, "rethrow_rec");
        llvm::Value* const oldThunkSlot = ctx.excRecordField(rec, 1, "exc_thunk_slot");
        thunk = ctx.builder.CreateLoad(ptrTy, oldThunkSlot, "rethrow_thunk");
        static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(ptrTy), oldThunkSlot));
    } else {
        llvm::Function* const tf = excFreeThunk(excClass);
        thunk = tf != nullptr ? static_cast<llvm::Value*>(tf) : llvm::ConstantPointerNull::get(ptrTy);
    }
    static_cast<void>(ctx.builder.CreateStore(thunk, ctx.excRecordField(excAlloc, 1, "exc_thunk_slot")));

    // spec/22: the class name travels ALONG — without it no catch can select by type
    // (until 2026-10-18 __cxa_throw got nullptr as type info and every handler caught everything).
    llvm::Value* typeTag = nullptr;
    if (rethrowRec != nullptr) {
        llvm::Value* const rec = ctx.builder.CreateLoad(ptrTy, rethrowRec, "rethrow_rec2");
        typeTag = ctx.builder.CreateLoad(ptrTy, ctx.excRecordField(rec, 2, "exc_tag_slot"),
                                         "rethrow_tag");
    } else if (!excClass.empty()) {
        typeTag = ctx.builder.CreateGlobalString(excClass, "exc_type_tag");
    } else {
        typeTag = llvm::ConstantPointerNull::get(ptrTy);
    }
    static_cast<void>(ctx.builder.CreateStore(typeTag, ctx.excRecordField(excAlloc, 2, "exc_tag_slot")));

    // Record the exception's `message` (offset 0 of every Exception) for the top-level
    // uncaught handler in jitRun (spec/22).
    llvm::Value* const msgCharPtr = ctx.builder.CreateLoad(ptrTy, rawObj, "exc_msg_ptr");
    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_note_thrown_message", ctx.builder.getVoidTy(), {ptrTy}), {msgCharPtr}));

    decrefCurrentStmtTemps(ctx);
    llvm::Function* const throwFunc = ctx.getFunction("__cxa_throw", ctx.builder.getVoidTy(), {ptrTy, ptrTy, ptrTy});
    llvm::Value* const nullp = llvm::ConstantPointerNull::get(ptrTy);
    // Type info (context.h): the handler is still selected via the type tag, but a
    // null type_info makes Emscripten's __cxa_throw crash.  `rethrow` without a class of its own
    // keeps the tag and reports the base type here.
    llvm::Constant* const tinfo = ctx.getExcTypeInfo(excClass.empty() ? "Exception" : excClass);
    llvm::Function* const currentFunc = ctx.builder.GetInsertBlock()->getParent();
    if (llvm::BasicBlock* const ud = unwindDest(true); ud != nullptr) {
        llvm::BasicBlock* const unreachableBB = llvm::BasicBlock::Create(ctx.context, "throw_unreachable", currentFunc);
        static_cast<void>(ctx.builder.CreateInvoke(throwFunc, unreachableBB, ud, {excAlloc, tinfo, nullp}));
        ctx.builder.SetInsertPoint(unreachableBB);
    } else {
        static_cast<void>(ctx.builder.CreateCall(throwFunc, {excAlloc, tinfo, nullp}));
    }
    static_cast<void>(ctx.builder.CreateUnreachable());
    // a dead block keeps later statements of this scope off the terminated block
    ctx.builder.SetInsertPoint(llvm::BasicBlock::Create(ctx.context, "throw_dead", currentFunc));
}

void Compiler::visitIdxStmt(IdxStmt* idx) {
    // Resolve the container.  Supports plain variables ("g_foo"), the `<.`
    // shortcut for `this.<field>` inside class methods, and full `this.<field>`
    // / `obj.<field>` property paths via resolvePropertyWritePtr.
    std::string container = idx->container;
    if (container.rfind("<.", 0) == 0) { container = "this." + container.substr(2); }

    Symbol* sym = nullptr;
    Symbol propSym;  // backing storage when container is a property path
    const size_t dotPos = container.find('.');
    if (dotPos != std::string::npos) {
        std::string baseName = container.substr(0, dotPos);
        std::string propPath = container.substr(dotPos + 1);
        Symbol* const baseSym = resolveVariable(baseName);
        if (baseSym != nullptr) {
            std::string fieldTy;
            IRValue* const fieldPtr = resolvePropertyWritePtr(baseSym, propPath, fieldTy);
            if (fieldPtr != nullptr) {
                propSym.typeName       = fieldTy;
                propSym.ir_alloca_inst = fieldPtr;
                propSym.ir_type        = ctx.ir_gen->getPointerTy();
                if (llvm::Type* const lt = ctx.getLLVMType(fieldTy); lt != nullptr) {
                    propSym.ir_element_type = ctx.ir_gen->wrapType(lt);
                }
                sym = &propSym;
            }
        }
    }
    if (sym == nullptr) { sym = resolveVariable(container); }
    if (sym == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "idx: unknown variable '" + idx->container + "'");
        return;
    }

    // Evaluate indices
    std::vector<llvm::Value*> indexVals;
    for (auto& idxExpr : idx->indices) {
        IRValue* const v = visitExpression(idxExpr.get());
        if (v == nullptr) { return; }
        llvm::Value* raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v));
        if (raw->getType()->isIntegerTy(64)) {
            raw = ctx.builder.CreateTrunc(raw, ctx.builder.getInt32Ty());
        }
        indexVals.push_back(raw);
    }

    // Evaluate the value to store
    IRValue* const valIR = visitExpression(idx->value.get());
    const bool idxValOwnedTemp = (valIR != nullptr) ? inStringTempStack(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(valIR))) : false;
    if (valIR != nullptr) { consumeStringTemp(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(valIR))); } // spec/61: moved into element
    if (valIR == nullptr) { return; }
    llvm::Value* storeVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(valIR));

    const std::string& tName = sym->typeName;

    // ── array<T:N[:M[:...]]> ──
    if (tName.rfind("array<", 0) == 0 && tName.back() == '>') {
        std::string inner = tName.substr(6, tName.size() - 7);
        std::vector<std::string> parts;
        size_t pos = 0;
        while (pos < inner.size()) {
            const size_t sep = inner.find(':', pos);
            if (sep == std::string::npos) { parts.push_back(inner.substr(pos)); break; }
            parts.push_back(inner.substr(pos, sep - pos));
            pos = sep + 1;
        }
        llvm::Type* const elemTy = ctx.getLLVMType(parts[0]);
        std::vector<uint64_t> dims;
        for (size_t i = 1; i < parts.size(); ++i) {
            dims.push_back(std::stoull(parts[i]));
        }

        // spec/71 §4: every index inside its dimension (one index → the flat element count).
        {
            uint64_t total = 1;
            for (auto d : dims) { total *= d; }
            if (indexVals.size() == 1) {
                ListImpl::checkBounds(ctx, indexVals[0], ctx.builder.getInt32(static_cast<uint32_t>(total)));
            }
            else {
                for (size_t i = 0; i < indexVals.size() && i < dims.size(); ++i) {
                    ListImpl::checkBounds(ctx, indexVals[i], ctx.builder.getInt32(static_cast<uint32_t>(dims[i])));
                }
            }
        }
        // Compute flat index (row-major)
        llvm::Value* flatIdx = nullptr;
        if (indexVals.size() == 1) {
            flatIdx = indexVals[0];
        } else {
            flatIdx = indexVals[0];
            for (size_t i = 1; i < indexVals.size(); ++i) {
                uint64_t stride = 1;
                for (size_t j = i; j < dims.size(); ++j) { stride *= dims[j]; }
                flatIdx = ctx.builder.CreateMul(flatIdx, ctx.builder.getInt32(static_cast<uint32_t>(stride)));
                flatIdx = ctx.builder.CreateAdd(flatIdx, indexVals[i]);
            }
        }

        uint64_t totalCount = 1;
        for (auto d : dims) { totalCount *= d; }
        llvm::Type* const arrTy = llvm::ArrayType::get(elemTy, totalCount);
        llvm::Value* const arrPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
            sym->ir_alloca_inst != nullptr ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst)));
        llvm::Value* const elemPtr = ctx.builder.CreateGEP(arrTy, arrPtr,
            {ctx.builder.getInt32(0), flatIdx}, "arr_idx_gep");

        // Type coercion for store value.
        // Arrays now support C-like pointer/value semantics:
        // - ptr<T> elements store raw addresses
        // - struct elements store the full struct value inline
        if (storeVal->getType() != elemTy) {
            if (elemTy->isPointerTy() && storeVal->getType()->isPointerTy()) {
                storeVal = ctx.builder.CreatePointerCast(storeVal, elemTy, "idx_pcast");
            } else if (elemTy->isStructTy() && storeVal->getType()->isPointerTy()) {
                const uint64_t sz = ctx.module().getDataLayout().getTypeAllocSize(elemTy);
                llvm::Value* const tmp = ctx.createEntryAlloca(elemTy);
                llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
                llvm::Function* const memcpyFunc = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(memcpyFunc, {
                    tmp,
                    storeVal,
                    ctx.getSizeConst(sz)
                }));
                storeVal = ctx.builder.CreateLoad(elemTy, tmp, "idx_struct_from_ptr");
            } else if (elemTy->isFloatingPointTy() && storeVal->getType()->isIntegerTy()) {
                storeVal = ctx.builder.CreateSIToFP(storeVal, elemTy, "idx_i2f");
            } else if (elemTy->isFloatingPointTy() && storeVal->getType()->isFloatingPointTy()) {
                storeVal = ctx.builder.CreateFPCast(storeVal, elemTy, "idx_fcast");
            } else if (elemTy->isIntegerTy() && storeVal->getType()->isIntegerTy()) {
                storeVal = ctx.builder.CreateZExtOrTrunc(storeVal, elemTy, "idx_icast");
            } else if (elemTy->isIntegerTy() && storeVal->getType()->isFloatingPointTy()) {
                storeVal = coerceFloatToIntegral(ctx, storeVal, elemTy, parts[0]);
            } else {
                LOG_ERROR(ctx.fmtLoc() + "idx: incompatible value for array element store");
                return;
            }
        }

        static_cast<void>(ctx.builder.CreateStore(storeVal, elemPtr));
        return;
    }

    // ── buffer<T> (spec/71 §1.3): overwrite element i of the written data; out of range throws ──
    if (tName.rfind("buffer<", 0) == 0 && tName.back() == '>') {
        std::string elemName = tName.substr(7, tName.size() - 8);
        llvm::Type* const elemTy = ctx.getLLVMType(elemName);
        llvm::Type* const bufTy  = ctx.getLLVMType("buffer");
        llvm::Type* const i8p    = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* buf = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
            sym->ir_alloca_inst != nullptr ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst)));
        if (sym->is_byref_arg) { buf = ctx.builder.CreateLoad(i8p, buf, "byref_deref_bidx"); }
        if (indexVals.empty() || elemTy == nullptr) { LOG_ERROR(ctx.fmtLoc() + "idx: buffer<T> requires one index"); return; }
        const uint32_t esz = static_cast<uint32_t>(ctx.module().getDataLayout().getTypeAllocSize(elemTy));
        llvm::Value* const bytes = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(),
                                 ctx.builder.CreateStructGEP(bufTy, buf, 0, "bsz_ptr"), "buf_bytes");
        llvm::Value* const n = esz > 1 ? ctx.builder.CreateSDiv(bytes, ctx.builder.getInt32(esz), "buf_n") : bytes;
        ListImpl::checkBounds(ctx, indexVals[0], n);
        if (storeVal->getType() != elemTy) {
            if (elemTy->isFloatingPointTy() && storeVal->getType()->isIntegerTy()) {
                storeVal = ctx.builder.CreateSIToFP(storeVal, elemTy, "bidx_i2f");
            }
            else if (elemTy->isFloatingPointTy() && storeVal->getType()->isFloatingPointTy()) {
                storeVal = ctx.builder.CreateFPCast(storeVal, elemTy, "bidx_fcast");
            }
            else if (elemTy->isIntegerTy() && storeVal->getType()->isIntegerTy()) {
                storeVal = ctx.builder.CreateSExtOrTrunc(storeVal, elemTy, "bidx_icast");
            }
            else if (elemTy->isIntegerTy() && storeVal->getType()->isFloatingPointTy()) {
                storeVal = coerceFloatToIntegral(ctx, storeVal, elemTy, elemName);
            } else {
                // no other case
            }
        }
        llvm::Value* const data = ctx.builder.CreateLoad(i8p, ctx.builder.CreateStructGEP(bufTy, buf, 4, "bdata_fld"), "bdata");
        llvm::Value* const off = ctx.builder.CreateMul(ctx.builder.CreateSExtOrTrunc(indexVals[0], ctx.builder.getInt64Ty()),
                                                 ctx.builder.getInt64(esz), "boff");
        static_cast<void>(ctx.builder.CreateStore(storeVal, ctx.builder.CreateInBoundsGEP(ctx.builder.getInt8Ty(), data, off, "belem_ptr")));
        return;
    }

    // ── dyn_array<T> ──
    if (tName.rfind("dyn_array<", 0) == 0 && tName.back() == '>') {
        std::string elemName = tName.substr(10, tName.size() - 11);
        llvm::Type* const elemTy   = ctx.getLLVMType(elemName);
        llvm::Type* const i8p      = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Value* const ptrAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
            sym->ir_alloca_inst != nullptr ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst)));
        llvm::Value* const rawPtr  = ctx.builder.CreateLoad(i8p, ptrAlloca, "darr_base");
        llvm::Value* const typedPtr = ctx.builder.CreatePointerCast(rawPtr, elemTy->getPointerTo(), "darr_typed");
        if (indexVals.empty()) { LOG_ERROR("idx: dyn_array requires index"); return; }
        ListImpl::checkBounds(ctx, indexVals[0], ctx.builder.CreateCall(
            ctx.getFunction("aiml_darr_len", ctx.builder.getInt32Ty(), {i8p}), {rawPtr}, "darr_len"));   // spec/71 §4
        llvm::Value* const elemPtr = ctx.builder.CreateGEP(elemTy, typedPtr, indexVals[0], "darr_idx_gep");
        if (storeVal->getType() != elemTy) {
            if (elemTy->isFloatingPointTy() && storeVal->getType()->isIntegerTy()) {
                storeVal = ctx.builder.CreateSIToFP(storeVal, elemTy, "darr_i2f");
            }
            else if (elemTy->isFloatingPointTy() && storeVal->getType()->isFloatingPointTy()) {
                storeVal = ctx.builder.CreateFPCast(storeVal, elemTy, "darr_fcast");
            }
            else if (elemTy->isIntegerTy() && storeVal->getType()->isIntegerTy()) {
                storeVal = ctx.builder.CreateZExtOrTrunc(storeVal, elemTy, "darr_icast");
            }
            else if (elemTy->isIntegerTy() && storeVal->getType()->isFloatingPointTy()) {
                storeVal = coerceFloatToIntegral(ctx, storeVal, elemTy, elemName);
            } else {
                // no other case
            }
        }
        static_cast<void>(ctx.builder.CreateStore(storeVal, elemPtr));
        return;
    }

    // ── list<T> ──
    if (tName.rfind("list<", 0) == 0 && tName.back() == '>') {
        std::string elemName = tName.substr(5, tName.size() - 6);
        llvm::Type* const elemTy = ctx.getLLVMType(elemName);
        llvm::Value* listPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
            sym->ir_alloca_inst != nullptr ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst)));
        // Byref-arg: alloca holds a pointer to the list-struct; dereference
        // before GEP into element slots.  Without this, ListImpl::getElementPtr
        // reads `dataPtr` at the wrong offset (treating the ptr-slot itself
        // as a list-struct), corrupting nearby heap memory (often the next
        // Kv handle, manifesting as "std::mutex: Invalid argument").
        // visitVariable's read path handles this via implicit deref; the
        // write path needs the same logic.
        if (sym->is_byref_arg) {
            llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
            listPtr = ctx.builder.CreateLoad(ptrTy, listPtr, "byref_list_deref");
        }
        if (indexVals.empty()) { LOG_ERROR("idx: list requires at least one index"); return; }
        ListImpl::checkIndex(ctx, listPtr, indexVals[0]);   // spec/10: out of range throws

        // Trailing member path: idx: [list, i, .field, value] writes element[i].field = value. Get a
        // pointer to the element (a %M* for a refcount model, else the inline struct slot), resolve
        // the member path on it, then coerce+store the value into the final field.
        if (!idx->memberPath.empty()) {
            auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
            llvm::Value* elemBase = nullptr;
            if (ctx.isRefcountModel(elemName)) {
                llvm::Value* const slot = ListImpl::getElementPtr(ctx, listPtr, indexVals[0], i8p);
                elemBase = ctx.builder.CreateLoad(i8p, slot, "idx_mp_modelptr");
            } else {
                elemBase = ListImpl::getElementPtr(ctx, listPtr, indexVals[0], elemTy);
            }
            std::string joined;
            for (size_t i = 0; i < idx->memberPath.size(); ++i) {
                joined += (i != 0 ? "." : "") + idx->memberPath[i];
            }
            Symbol elemSym;
            elemSym.typeName       = elemName;
            elemSym.ir_alloca_inst = ctx.ir_gen->wrap(elemBase);
            if (ctx.classes.count(elemName) != 0 && ctx.classes[elemName].type != nullptr) {
                elemSym.ir_element_type = ctx.ir_gen->wrapType(ctx.classes[elemName].type);
            }
            std::string fldTypeName;
            IRValue* const fldPtr = resolvePropertyWritePtr(&elemSym, joined, fldTypeName);
            if (fldPtr == nullptr || fldTypeName.empty()) {
                LOG_ERROR(ctx.fmtLoc() + "idx: member path '" + joined + "' unresolved on element of " + tName);
                return;
            }
            // spec/61 §5.5/§5.7: a container FIELD of the element holds a handle. Replace it like
            // `set: [obj.field, src]`: secure the new handle (incref; the source keeps its own), then
            // release the old one, then store — never write the value over the container block.
            if (ctx.memV3 && ctx.isMemV3ContainerHandle(fldTypeName)) {
                auto* const p8 = llvm::PointerType::get(ctx.context, 0);
                std::string slotType;
                IRValue* const slotIR = resolvePropertyWritePtr(&elemSym, joined, slotType, /*wantContainerSlot=*/true);
                llvm::Value* newH = nullptr;
                if (auto* const ve = dynamic_cast<VariableExpr*>(idx->value.get()); ve != nullptr) {
                    if (Symbol* const vs = resolveVariable(ve->name); vs != nullptr) {
                        llvm::Value* const vslot = (vs->ir_alloca_inst != nullptr)
                            ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(vs->ir_alloca_inst)) : vs->alloca_inst;
                        if (vslot != nullptr && vs->typeName == fldTypeName) { newH = ctx.builder.CreateLoad(p8, vslot, "idx_fld_newh"); }
                    }
                }
                if (slotIR == nullptr || newH == nullptr) {
                    LOG_ERROR(ctx.fmtLoc() + "idx: replacing the container field '" + joined +
                        "' needs a local " + fldTypeName + " variable as the value");
                    return;
                }
                llvm::Value* const slot = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(slotIR));
                std::string kind = fldTypeName.rfind("map<", 0) == 0 ? "map"
                    : (fldTypeName == "buffer" || fldTypeName.rfind("buffer<", 0) == 0) ? "buffer" : "list";
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_" + kind + "_handle_incref", ctx.builder.getVoidTy(), {p8}), { newH }));
                llvm::Value* const oldH = ctx.builder.CreateLoad(p8, slot, "idx_fld_oldh");
                llvm::Type* const i32Ty = ctx.builder.getInt32Ty();
                llvm::Type* const i64Ty = ctx.builder.getInt64Ty();
                llvm::Value* const nullp = llvm::ConstantPointerNull::get(p8);
                if (kind == "buffer") {
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_buffer_handle_release", ctx.builder.getVoidTy(), {p8}), { oldH }));
                } else if (kind == "list") {
                    std::string en = fldTypeName.substr(5, fldTypeName.size() - 6);
                    int32_t ek = 0; int64_t es = 8; llvm::GlobalVariable* sn = nullptr; int32_t snc = 0;
                    classifyListElem(en, ek, es, sn, snc);
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_list_handle_release", ctx.builder.getVoidTy(), {p8, i32Ty, i64Ty, p8, i32Ty}),
                        { oldH, ctx.builder.getInt32(ek), ctx.builder.getInt64(es), sn != nullptr ? static_cast<llvm::Value*>(sn) : nullp, ctx.builder.getInt32(snc) }));
                } else {
                    std::string inr = fldTypeName.substr(4, fldTypeName.size() - 5);
                    const size_t col = inr.find(':');
                    std::string kn = col == std::string::npos ? inr : inr.substr(0, col);
                    std::string vn = col == std::string::npos ? std::string("i32") : inr.substr(col + 1);
                    const int32_t kk = (kn == "string") ? 1 : 0;
                    const int32_t vk = (vn == "string") ? 1 : (ctx.isRefcountModel(vn) ? 3 : 0);
                    static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_map_handle_release", ctx.builder.getVoidTy(), {p8, i32Ty, i64Ty, i32Ty, i64Ty, p8, i32Ty}),
                        { oldH, ctx.builder.getInt32(kk), ctx.builder.getInt64(ctx.ptrStride()), ctx.builder.getInt32(vk), ctx.builder.getInt64(ctx.ptrStride()), nullp, ctx.builder.getInt32(0) }));
                }
                static_cast<void>(ctx.builder.CreateStore(newH, slot));
                return;
            }
            llvm::Type* const fldTy = ctx.getLLVMType(fldTypeName);
            llvm::Value* const fp = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(fldPtr));
            // spec/61 §5.5/§7: a STRING field of the element owns its string — secure the new one
            // (adopt an owned temp, else dup), release the old one, store (as list<string> set(i)).
            if (fldTypeName == "string" && ctx.lifetimeDropsEnabled && storeVal->getType()->isPointerTy()) {
                auto* const p8 = llvm::PointerType::get(ctx.context, 0);
                llvm::Value* const newS = idxValOwnedTemp ? storeVal
                    : ctx.builder.CreateCall(ctx.getFunction("aiml_str_dup", p8, {p8}), { storeVal }, "idx_fld_str_own");
                llvm::Value* const oldS = ctx.builder.CreateLoad(p8, fp, "idx_fld_old_str");
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {p8}), { oldS }));
                static_cast<void>(ctx.builder.CreateStore(newS, fp));
                return;
            }
            if (storeVal->getType() != fldTy) {
                if (fldTy->isIntegerTy() && storeVal->getType()->isIntegerTy()) {
                    storeVal = ctx.builder.CreateZExtOrTrunc(storeVal, fldTy, "idx_mp_icast");
                }
                else if (fldTy->isFloatingPointTy() && storeVal->getType()->isIntegerTy()) {
                    storeVal = ctx.builder.CreateSIToFP(storeVal, fldTy, "idx_mp_i2f");
                }
                else if (fldTy->isFloatingPointTy() && storeVal->getType()->isFloatingPointTy()) {
                    storeVal = ctx.builder.CreateFPCast(storeVal, fldTy, "idx_mp_fcast");
                }
                else if (fldTy->isIntegerTy() && storeVal->getType()->isFloatingPointTy()) {
                    storeVal = coerceFloatToIntegral(ctx, storeVal, fldTy, fldTypeName);
                }
                else if (fldTy->isPointerTy() && storeVal->getType()->isPointerTy()) {
                    storeVal = ctx.builder.CreatePointerCast(storeVal, fldTy, "idx_mp_pcast");
                } else {
                    // no other case
                }
            }
            static_cast<void>(ctx.builder.CreateStore(storeVal, fp));
            return;
        }

        // AIML v2 P3: list<Model> slot holds a %M* reference. Store the new pointer with
        // incref-new-BEFORE-decref-old so the self-alias write-back `idx:[c,i,at(c,i)]` is safe
        // (decref-first could free the object at refcount 1 before we re-store it).
        if (ctx.isRefcountModel(elemName)) {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            auto ciElem = ctx.classes.find(elemName);
            llvm::Value* const slot = ListImpl::getElementPtr(ctx, listPtr, indexVals[0], i8p);
            llvm::Value* const newObj = (storeVal->getType() == i8p) ? storeVal
                                  : ctx.builder.CreateBitCast(storeVal, i8p, "idx_modelptr");
            llvm::Function* const inc = ctx.getFunction("aiml_model_incref", ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(inc, { newObj }));
            if (ctx.lifetimeDropsEnabled && ciElem != ctx.classes.end() && ciElem->second.serNodesVar != nullptr) {
                llvm::Value* const oldObj = ctx.builder.CreateLoad(i8p, slot, "idx_old_modelptr");
                llvm::Function* const dref = ctx.getFunction("aiml_model_decref", ctx.builder.getVoidTy(),
                    {i8p, i8p, ctx.builder.getInt32Ty()});
                static_cast<void>(ctx.builder.CreateCall(dref, { oldObj, ciElem->second.serNodesVar,
                                               ctx.builder.getInt32(ciElem->second.serNodesCount) }));
            }
            static_cast<void>(ctx.builder.CreateStore(newObj, slot));
            return;
        }
        // spec/61 §5.7 (memV3): a NESTED CONTAINER element is a HANDLE. Replace = secure-before-
        // release: incref the new inner handle, decref the OLD slot handle (via its handle-rooted
        // descriptor → recursive release at rc 0), then store the new handle. Self-alias safe
        // (incref-before-decref). No-op only when the slot already holds the same handle.
        if (ctx.memV3 && ctx.isMemV3ContainerHandle(elemName)) {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* const slot = ListImpl::getElementPtr(ctx, listPtr, indexVals[0], i8p);
            // source handle pointer: read the value local's slot (deref would give the struct).
            llvm::Value* newHp = nullptr;
            if (auto* const vv = dynamic_cast<VariableExpr*>(idx->value.get()); vv != nullptr) {
                if (Symbol* const s = resolveVariable(vv->name); s != nullptr) {
                    llvm::Value* const vs = (s->ir_alloca_inst != nullptr)
                        ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(s->ir_alloca_inst)) : s->alloca_inst;
                    if (vs != nullptr) { newHp = ctx.builder.CreateLoad(i8p, vs, "idx_newinnerh"); }
                }
            }
            if (newHp == nullptr) { newHp = (storeVal->getType() == i8p) ? storeVal
                               : ctx.builder.CreateBitCast(storeVal, i8p, "idx_newinnerh_c"); }
            const char* const incF = (elemName.rfind("map<", 0) == 0) ? "aiml_map_handle_incref"
                : (elemName == "buffer" || elemName.rfind("buffer<", 0) == 0) ? "aiml_buffer_handle_incref"
                : "aiml_list_handle_incref";
            if (!isOwningContainerCall(idx->value.get(), elemName)) {
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(incF, ctx.builder.getVoidTy(), {i8p}), { newHp }));
            }
            if (ctx.lifetimeDropsEnabled) {
                int32_t nc = 0; llvm::GlobalVariable* const ed = elemHandleSerNodes(elemName, nc);
                if (ed != nullptr) {
                    llvm::Function* const dfree = ctx.getFunction("aiml_ser_free_decoded",
                        ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
                    static_cast<void>(ctx.builder.CreateCall(dfree, { slot, ed, ctx.builder.getInt32(nc) }));  // decref old, nulls slot
                }
            }
            static_cast<void>(ctx.builder.CreateStore(newHp, slot));
            consumeStringTemp(newHp);
            return;
        }
        // spec/61 §5.5 (memV3): list<ptr<T>> element = an OWNING box (unique owner). set(i) replaces
        // it → the OLD box is released (deep-free its fields + free the shell) BEFORE the new box's
        // pointer is stored (the new box is moved in). Without this the replaced box + its heap
        // leaked (probe 05: the "bolt" Card). Plain-pointer elemTy → not the struct/model path below.
        // spec/61 §5.5: list<ptr<Interface>> element = an owning fat pointer {obj, vtable} → release
        // the old object through its vtable free slot, store the new fat pointer (moved in).
        if (ctx.memV3 && elemName.rfind("ptr<", 0) == 0 && elemName.back() == '>'
            && ctx.interfaces.count(elemName.substr(4, elemName.size() - 5)) != 0 && storeVal->getType()->isStructTy()) {
            std::string iface = elemName.substr(4, elemName.size() - 5);
            llvm::Value* const slot = ListImpl::getElementPtr(ctx, listPtr, indexVals[0], storeVal->getType());
            if (ctx.lifetimeDropsEnabled) {
                CompilerContext::ScopeDrop old;
                old.addr = slot;
                old.kind = 5;
                old.fatPtrType = storeVal->getType();
                old.ifaceMethodCount = static_cast<int>(ctx.interfaces[iface].methods.size());
                emitScopeDrop(ctx, old);
            }
            static_cast<void>(ctx.builder.CreateStore(storeVal, slot));
            consumeLocalDrop(idx->value.get());
            return;
        }
        if (ctx.memV3 && elemName.rfind("ptr<", 0) == 0 && elemName.back() == '>') {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            std::string boxed = elemName.substr(4, elemName.size() - 5);
            auto bi = ctx.classes.find(boxed);
            llvm::Value* const slot = ListImpl::getElementPtr(ctx, listPtr, indexVals[0], i8p);
            llvm::Value* const newObj = (storeVal->getType() == i8p) ? storeVal
                                  : ctx.builder.CreateBitCast(storeVal, i8p, "idx_ptrbox");
            if (ctx.lifetimeDropsEnabled) {
                llvm::Value* const oldObj = ctx.builder.CreateLoad(i8p, slot, "idx_old_ptrbox");
                if (bi != ctx.classes.end() && bi->second.hasHeapFields && bi->second.serNodesVar != nullptr) {
                    llvm::Function* const dfree = ctx.getFunction("aiml_ser_free_decoded",
                        ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
                    static_cast<void>(ctx.builder.CreateCall(dfree, { oldObj, bi->second.serNodesVar,
                                                    ctx.builder.getInt32(bi->second.serNodesCount) }));
                }
                llvm::Function* const fr = ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p});
                static_cast<void>(ctx.builder.CreateCall(fr, { oldObj }));
            }
            static_cast<void>(ctx.builder.CreateStore(newObj, slot));
            // The new box is MOVED into the list (the list now owns it) → drop the source local's
            // scope-cleanup so it is not freed twice (mirrors push at ast_compiler_call.cpp).
            consumeLocalDrop(idx->value.get());
            return;
        }
        llvm::Value* const elemPtr = ListImpl::getElementPtr(ctx, listPtr, indexVals[0], elemTy);

        // spec/61 §5.5: list<string> set(i) — secure the new string (adopt an owned temp, else dup
        // like push), release the old element, store.
        if (elemName == "string" && ctx.lifetimeDropsEnabled && storeVal->getType()->isPointerTy()) {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
            llvm::Value* const newS = idxValOwnedTemp ? storeVal
                : ctx.builder.CreateCall(ctx.getFunction("aiml_str_dup", i8p, {i8p}), { storeVal }, "idx_str_own");
            llvm::Value* const oldS = ctx.builder.CreateLoad(i8p, elemPtr, "idx_old_str");
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_str_decref", ctx.builder.getVoidTy(), {i8p}), { oldS }));
            static_cast<void>(ctx.builder.CreateStore(newS, elemPtr));
            return;
        }

        // struct elements + pointer-typed source: memcpy the whole struct.
        // Without this, CreateStore would only write pointer-size bytes
        // (typically 8) into a slot meant for the full struct (e.g. 24+
        // bytes for a model with multiple fields), corrupting both the
        // list element and adjacent heap memory.
        // spec/61 §4.2: a VALUE-MODEL element store (`idx: [list, i, ent]`, e.g. store_entry_at's
        // sez[pos]=ent) must OWN an independent heap. A shallow store/memcpy shares the source's
        // inline list/map buffers with the list slot → double-free when both the source and the
        // container drop (the 9rooms combat store_entry_at / creature-cost path). It also overwrites
        // the old element WITHOUT freeing it → leak. So (drops-on) free the old element, then
        // DEEP-COPY the source into the slot. Handles the source as either an element POINTER or a
        // loaded struct VALUE (spilled to a temp). The member-store deep-copy analyzer skips index
        // targets (dashIdx), so index stores are handled here.
        if (elemTy->isStructTy()) {
            auto ciElem = ctx.classes.find(elemName);
            const bool modelElem = ctx.lifetimeDropsEnabled && ciElem != ctx.classes.end()
                && ciElem->second.hasHeapFields && ciElem->second.serNodesVar != nullptr && ciElem->second.type != nullptr
                && !(llvm::cast<llvm::StructType>(elemTy)->hasName()
                     && llvm::cast<llvm::StructType>(elemTy)->getName().starts_with("AimlFatPtr_"));
            llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
            // spec/61 §5.5: a FRESH owned source (producer / copy / clone / deserialize call) cannot alias
            // the slot → free the old element and MOVE the temp in (deep-copying it would orphan it).
            bool freshModelSrc = false;
            if (modelElem) { if (auto* const fc = dynamic_cast<CallExpr*>(idx->value.get()); fc != nullptr) {
                const std::string& fn = fc->functionName;
                const bool copyCall = fn == "sys.clone" || fn == "sys.copy" || fn == "sys.deserialize";
                freshModelSrc = copyCall ? true : !ownedModelCallType(fc).empty();
            } }
            if (modelElem && freshModelSrc) {
                llvm::Value* srcAddr = storeVal;
                if (!storeVal->getType()->isPointerTy()) {
                    llvm::AllocaInst* const tmp = ctx.createEntryAlloca(elemTy, "idx_fresh");
                    static_cast<void>(ctx.builder.CreateStore(storeVal, tmp));
                    srcAddr = tmp;
                }
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                    {ptrTy, ptrTy, ctx.builder.getInt32Ty()}),
                    { elemPtr, ciElem->second.serNodesVar, ctx.builder.getInt32(ciElem->second.serNodesCount) }));
                const uint64_t fsz = ctx.module().getDataLayout().getTypeAllocSize(elemTy);
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()}),
                    { elemPtr, srcAddr, ctx.getSizeConst(fsz) }));
                return;
            }
            if (modelElem) {
                // source address: an element pointer directly, or spill the loaded struct to a temp
                llvm::Value* srcAddr = nullptr;
                if (storeVal->getType()->isPointerTy()) {
                    srcAddr = storeVal;
                } else {
                    llvm::AllocaInst* const tmp = ctx.createEntryAlloca(elemTy, "idx_src");
                    static_cast<void>(ctx.builder.CreateStore(storeVal, tmp));
                    srcAddr = tmp;
                }
                // CRITICAL ordering: the source may ALIAS the destination slot — the write-back
                // idiom `idx: [c, i, at(c, i)]` (store_entry_at/remove_entry_at) passes a view of the
                // very slot being written. So deep-copy the source into an INDEPENDENT temp FIRST
                // (while the source is still valid), THEN free the old slot, THEN move the temp in.
                // Freeing the slot before the copy would read freed memory in enc() → SIGSEGV.
                const uint64_t esz = ctx.module().getDataLayout().getTypeAllocSize(elemTy);
                llvm::AllocaInst* const indep = ctx.createEntryAlloca(elemTy, "idx_indep");
                static_cast<void>(ctx.builder.CreateStore(llvm::ConstantAggregateZero::get(elemTy), indep));
                llvm::Function* const dc = ctx.getFunction("aiml_ser_deep_copy",
                    ctx.builder.getVoidTy(), {ptrTy, ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                static_cast<void>(ctx.builder.CreateCall(dc, { indep, srcAddr, ciElem->second.serNodesVar,
                                             ctx.builder.getInt32(ciElem->second.serNodesCount) }));
                llvm::Function* const freeFn = ctx.getFunction("aiml_ser_free_decoded",
                    ctx.builder.getVoidTy(), {ptrTy, ptrTy, ctx.builder.getInt32Ty()});
                static_cast<void>(ctx.builder.CreateCall(freeFn, { elemPtr, ciElem->second.serNodesVar,
                                                 ctx.builder.getInt32(ciElem->second.serNodesCount) }));
                llvm::Function* const mcf = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(mcf, { elemPtr, indep, ctx.getSizeConst(esz) }));
                return;
            }
            if (storeVal->getType()->isPointerTy()) {
                const uint64_t sz = ctx.module().getDataLayout().getTypeAllocSize(elemTy);
                llvm::Function* const memcpyFunc = ctx.getFunction("memcpy",
                    ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
                static_cast<void>(ctx.builder.CreateCall(memcpyFunc,
                    {elemPtr, storeVal, ctx.getSizeConst(sz)}));
                return;
            }
        }

        if (storeVal->getType() != elemTy) {
            if (elemTy->isFloatingPointTy() && storeVal->getType()->isIntegerTy()) {
                storeVal = ctx.builder.CreateSIToFP(storeVal, elemTy);
            }
            else if (elemTy->isFloatingPointTy() && storeVal->getType()->isFloatingPointTy()) {
                storeVal = ctx.builder.CreateFPCast(storeVal, elemTy);
            }
            else if (elemTy->isIntegerTy() && storeVal->getType()->isIntegerTy()) {
                storeVal = ctx.builder.CreateZExtOrTrunc(storeVal, elemTy);
            }
            else if (elemTy->isIntegerTy() && storeVal->getType()->isFloatingPointTy()) {
                storeVal = coerceFloatToIntegral(ctx, storeVal, elemTy, elemName);
            } else {
                // no other case
            }
        }

        static_cast<void>(ctx.builder.CreateStore(storeVal, elemPtr));
        return;
    }

    // ── tensor ──
    if (tName == "tensor") {
        llvm::Value* const tPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
            sym->ir_alloca_inst != nullptr ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst)));
        llvm::Value* const tensorVal = ctx.builder.CreateLoad(ctx.builder.getInt8Ty()->getPointerTo(), tPtr);
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        llvm::Type* const f32 = ctx.builder.getFloatTy();
        // Coerce value to f32
        if (storeVal->getType()->isIntegerTy()) {
            storeVal = ctx.builder.CreateSIToFP(storeVal, f32);
        }
        else if (storeVal->getType()->isDoubleTy()) {
            storeVal = ctx.builder.CreateFPTrunc(storeVal, f32);
        } else {
            // no other case
        }
        // spec/71 §1.5/§4: a flat index into the elements; out of range throws.
        ListImpl::checkBounds(ctx, indexVals[0], ctx.builder.CreateCall(
            ctx.getFunction("aiml_tensor_size", i32, {i8p}), {tensorVal}, "tensor_len"));
        llvm::Function* const setFn = ctx.getFunction("aiml_tensor_set_flat", ctx.builder.getVoidTy(), {i8p, i32, f32});
        static_cast<void>(ctx.builder.CreateCall(setFn, {tensorVal, indexVals[0], storeVal}));
        return;
    }

    LOG_ERROR(ctx.fmtLoc() + "idx: unsupported container type '" + tName + "'");
}

// store: [ptr_var, value, (optional)depth]  → deref-write through a pointer.
// Loads depth times from the ptr slot, then writes value to the final address.
//   depth=1:  v = load slot; store value -> v
//   depth=2:  v1 = load slot; v2 = load v1; store value -> v2
//   depth=N:  N loads then store.
void Compiler::visitStoreStmt(StoreStmt* st) {
    Symbol* const sym = resolveVariable(st->target);
    if (sym == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "store: undefined pointer variable '" + st->target + "'");
        return;
    }
    // A `store` target is a pointer we deref-write through: an owning `ptr<T>` OR a borrow `ref<T>`
    // (both are target-pointer slots). A `ref<T>` out-parameter (§8: a borrow that must NOT take
    // ownership — unlike `ptr<T>` which moves) is the correct spelling for a copy-out fill, so store
    // must accept it. The pointed-to type strips one `ptr<`/`ref<` layer either way (4-char prefix).
    auto isPtrLike = [](const std::string& t){
        return (t.rfind("ptr<", 0) == 0 || t.rfind("ref<", 0) == 0) && !t.empty() && t.back() == '>';
    };
    if (!isPtrLike(sym->typeName)) {
        LOG_ERROR(ctx.fmtLoc() + "store: target '" + st->target
                  + "' is not a pointer or borrow (type=" + sym->typeName + ")");
        return;
    }
    // Determine innermost pointed-to type by stripping `depth` `ptr<...>`/`ref<...>`-layers.
    std::string remaining = sym->typeName;
    for (int32_t i = 0; i < st->depth; ++i) {
        if (!isPtrLike(remaining)) {
            LOG_ERROR(ctx.fmtLoc() + "store: depth=" + std::to_string(st->depth)
                      + " exceeds pointer nesting of '" + sym->typeName + "'");
            return;
        }
        remaining = remaining.substr(4, remaining.size() - 5);
    }
    llvm::Type* const innerTy = ctx.getLLVMType(remaining);
    if (innerTy == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "store: cannot resolve inner type '" + remaining + "'");
        return;
    }

    // spec/04_1 §3 + §7a: the destination's type is the context that types the real literals
    // being stored, so `set: [rate_f64, { "/": [1.0, 3.0] }]` divides in f64.
    llvm::Type* const savedStoreLitTy = ctx.floatLitTy;
    llvm::Type* const savedStoreResTy = ctx.floatResultTy;
    if (innerTy != nullptr && innerTy->isFloatingPointTy()) { ctx.floatLitTy = innerTy; ctx.floatResultTy = innerTy; }
    IRValue* const val = visitExpression(st->value.get());
    ctx.floatLitTy = savedStoreLitTy;
    ctx.floatResultTy = savedStoreResTy;
    if (val != nullptr) { consumeStringTemp(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val))); } // spec/61: moved via store
    if (val == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "store: failed to evaluate value expression");
        return;
    }
    llvm::Value* storeVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(val));

    // Coerce primitive width if needed.
    if (storeVal->getType() != innerTy) {
        if (innerTy->isIntegerTy() && storeVal->getType()->isIntegerTy()) {
            storeVal = ctx.builder.CreateZExtOrTrunc(storeVal, innerTy, "store_coerce");
        } else if (innerTy->isFloatingPointTy() && storeVal->getType()->isIntegerTy()) {
            storeVal = ctx.builder.CreateSIToFP(storeVal, innerTy, "store_coerce_fp");
        } else if (innerTy->isFloatingPointTy() && storeVal->getType()->isFloatingPointTy()) {
            if (llvm::Constant* const c = floatLiteralIn(st->value.get(), innerTy); c != nullptr) { storeVal = c; }   // spec/04_1 §7a
            else { storeVal = ctx.builder.CreateFPCast(storeVal, innerTy, "store_coerce_fp"); }
        } else {
            // No other case.
        }
    }

    // Walk pointer-chain: start at sym->alloca (slot), then `depth` loads of ptr-type
    // give us the final write-address.
    llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
    llvm::Value* cur = (sym->ir_alloca_inst != nullptr)
        ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(sym->ir_alloca_inst))
        : sym->alloca_inst;
    for (int32_t i = 0; i < st->depth; ++i) {
        cur = ctx.builder.CreateLoad(ptrTy, cur, "store_chain_" + std::to_string(i));
    }

    // spec/61 §7: `store: [ref<Model>, view]` where Model is a VALUE model with heap fields (the
    // find_*_entry / copy-out out-parameter fill, out-param spelled `ref<Model>` = borrow, §8) is a
    // VALUE assignment = member-wise **SHARE**: bit-copy the struct, then **retain** (incref each
    // string/container/shared field) so dst and src co-own with a balanced refcount — each side's
    // later drop decrefs once → freed exactly once. A plain CreateStore would share WITHOUT the
    // incref → both free the same heap (the ZoneEntry/PlayerState out-param double-free,
    // test_mana_pick / find_noncombat_entry); a deep-copy would violate §7 (deep independence is
    // `clone`, not a plain store). `at`/`get` on a value-model element is a `ref` borrow (§5.4), so
    // its fields alias the container element — retain balances that aliasing. isRefcountModel (%M*)
    // is handled below.
    if (ctx.memV3 && !ctx.isRefcountModel(remaining)) {
        auto vci = ctx.classes.find(remaining);
        if (vci != ctx.classes.end() && vci->second.hasHeapFields && vci->second.serNodesVar != nullptr) {
            std::string srcTn;
            IRValue* const srcAddrV = emitLValueAddress(st->value.get(), srcTn);
            if (srcAddrV != nullptr) {
                llvm::Value* const srcAddr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(srcAddrV));
                llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                // Self-store guard (`store: [p, *p-ish]`): freeing dst would free src.
                llvm::Value* const same = ctx.builder.CreateICmpEQ(srcAddr, cur, "store_self_vm");
                llvm::Function* const fn = ctx.builder.GetInsertBlock()->getParent();
                llvm::BasicBlock* const doBB   = llvm::BasicBlock::Create(ctx.context, "store_vm_share", fn);
                llvm::BasicBlock* const postBB = llvm::BasicBlock::Create(ctx.context, "store_vm_post", fn);
                static_cast<void>(ctx.builder.CreateCondBr(same, postBB, doBB));
                ctx.builder.SetInsertPoint(doBB);
                // release dst's (freshly-decl'd, empty) heap first, then bit-copy + retain (share)
                llvm::Function* const freeFn = ctx.getFunction("aiml_ser_free_decoded",
                    ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
                static_cast<void>(ctx.builder.CreateCall(freeFn, { cur, vci->second.serNodesVar,
                                                 ctx.builder.getInt32(vci->second.serNodesCount) }));
                const uint64_t vsz = ctx.module().getDataLayout().getTypeAllocSize(vci->second.type);
                static_cast<void>(ctx.builder.CreateMemCpy(cur, llvm::MaybeAlign(8), srcAddr, llvm::MaybeAlign(8),
                                         ctx.builder.getInt64(vsz)));
                llvm::Function* const rtn = ctx.getFunction("aiml_ser_retain",
                    ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
                static_cast<void>(ctx.builder.CreateCall(rtn, { cur, vci->second.serNodesVar,
                                              ctx.builder.getInt32(vci->second.serNodesCount) }));
                static_cast<void>(ctx.builder.CreateBr(postBB));
                ctx.builder.SetInsertPoint(postBB);
                return;
            }
        }
    }

    // AIML v2: `store: [ptr<Model>, model_value]` — `*dst = src` is a VALUE assignment through the
    // pointer, so dst must end up with an INDEPENDENT copy of src's heap (the fill_header_widgets
    // deep-copy: the copy must survive the source being freed). Under v2 `src` is a %M* and `dst`
    // (`cur`) is the destination object address; a plain CreateStore would write the source POINTER
    // into dst's first field (nested lists lost). Free dst's current heap, then deep-copy src into it.
    if (ctx.isRefcountModel(remaining) && storeVal->getType()->isPointerTy()) {
        auto ci = ctx.classes.find(remaining);
        if (ci != ctx.classes.end() && ci->second.serNodesVar != nullptr) {
            llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
            // Skip a self-store (`store: [p, *p]`): freeing dst would free src too.
            llvm::Value* const same = ctx.builder.CreateICmpEQ(storeVal, cur, "store_self");
            llvm::Function* const fn = ctx.builder.GetInsertBlock()->getParent();
            llvm::BasicBlock* const doBB   = llvm::BasicBlock::Create(ctx.context, "store_deepcopy", fn);
            llvm::BasicBlock* const postBB = llvm::BasicBlock::Create(ctx.context, "store_post", fn);
            static_cast<void>(ctx.builder.CreateCondBr(same, postBB, doBB));
            ctx.builder.SetInsertPoint(doBB);
            llvm::Function* const freeFn = ctx.getFunction("aiml_ser_free_decoded",
                ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
            static_cast<void>(ctx.builder.CreateCall(freeFn, { cur, ci->second.serNodesVar,
                                             ctx.builder.getInt32(ci->second.serNodesCount) }));
            llvm::Function* const dcp = ctx.getFunction("aiml_ser_deep_copy",
                ctx.builder.getVoidTy(), {i8p, i8p, i8p, ctx.builder.getInt32Ty()});
            static_cast<void>(ctx.builder.CreateCall(dcp, { cur, storeVal, ci->second.serNodesVar,
                                          ctx.builder.getInt32(ci->second.serNodesCount) }));
            static_cast<void>(ctx.builder.CreateBr(postBB));
            ctx.builder.SetInsertPoint(postBB);
            return;
        }
    }

    static_cast<void>(ctx.builder.CreateStore(storeVal, cur));
}

} // namespace AST
} // namespace AIML
