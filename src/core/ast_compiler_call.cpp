#include <unordered_set>
#include "../sys/float_types.h"
#include "../sys/rt_libc.h"  // C library access goes through aiml::rt
#include "../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "collection_vocab.h"
#include "clearance_builtins.h"
#include "clearance_exports.h"
#include "ast_compiler.h"
#include "purity.h"
#include "list_impl.h"
#include "map_impl.h"
#include "buffer_impl.h"
#include "chan_impl.h"
#include "hashmap_impl.h"
#include "code_impl.h"
#include "string_utils.h"
#include "serialize_impl.h"
#include "../../src/sys/db_runtime.h"
#include "../../src/sys/arg_dump_runtime.h"   // ARG_* field codes
#include <deque>
#include <array>
#include <iostream>
#include <queue>
#include <set>
#include <map>
#include <cstdio>

namespace AIML {
namespace AST {

// spec/22 + spec/61 §9.3: an indirect call to user code unwinds through the current cleanup pad.
static llvm::CallBase* callOrInvoke(CompilerContext& ctx, llvm::FunctionType* fty, llvm::Value* callee,
                                    llvm::ArrayRef<llvm::Value*> args, const std::string& name) {
    if (llvm::BasicBlock* const ud = aimlUnwindDest(ctx, true); ud != nullptr) {
        llvm::BasicBlock* const cont = llvm::BasicBlock::Create(ctx.context, "invoke_cont",
                                                          ctx.builder.GetInsertBlock()->getParent());
        llvm::InvokeInst* const inv = ctx.builder.CreateInvoke(fty, callee, cont, ud, args, name);
        ctx.builder.SetInsertPoint(cont);
        return inv;
    }
    return ctx.builder.CreateCall(fty, callee, args, name);
}

// Reconstruct an expression back to single-line AIML flow-YAML.  Function
// bodies are built by the event-based parser, which keeps only a source Mark
// (no DOM) on each node — so YAML::Dump(sourceNode) is empty.  We render from
// the AST instead.  Used by the deprecation warning so the full call node is
// emitted greppable / parse-and-replaceable by downstream tooling.
static std::string exprToAiml(const Expr* e) {
    if (e == nullptr) { return "null"; }
    if (auto* const lit = dynamic_cast<const LiteralExpr*>(e); lit != nullptr) { return lit->value; }
    if (auto* const var = dynamic_cast<const VariableExpr*>(e); var != nullptr) { return var->name; }
    if (auto* const call = dynamic_cast<const CallExpr*>(e); call != nullptr) {
        std::string s = "{ call: [" + call->functionName;
        for (const auto& a : call->args) { s += ", " + exprToAiml(a.get()); }
        return s + "] }";
    }
    if (auto* const nw = dynamic_cast<const NewExpr*>(e); nw != nullptr) { return "{ new: " + nw->typeName + " }"; }
    if (auto* const at = dynamic_cast<const AtExpr*>(e); at != nullptr) {
        std::string s = "{ at: [" + exprToAiml(at->container.get());
        for (const auto& idx : at->indices) { s += ", " + exprToAiml(idx.get()); }
        return s + "] }";
    }
    if (auto* const bin = dynamic_cast<const BinaryExpr*>(e); bin != nullptr) {
        return "{ " + bin->op + ": [" + exprToAiml(bin->lhs.get()) + ", " +
               exprToAiml(bin->rhs.get()) + "] }";
    }
    if (auto* const un = dynamic_cast<const UnaryExpr*>(e); un != nullptr) {
        return "{ " + un->op + ": [" + exprToAiml(un->operand.get()) + "] }";
    }
    if (auto* const dl = dynamic_cast<const DictLiteralExpr*>(e); dl != nullptr) {
        std::string s = "{"; bool first = true;
        for (const auto& kv : dl->entriesExpr) {
            s += (first ? " " : ", ") + kv.first + ": " + exprToAiml(kv.second.get());
            first = false;
        }
        return s + " }";
    }
    if ((dynamic_cast<const StringInterpolationExpr*>(e)) != nullptr) { return "\"...\""; }
    return e->toString();
}

// ── fn<params:ret> type parser ────────────────────────────────────────────────
// Handles nested generics correctly, e.g. fn<map<string:string>:bool>
struct FnTypeInfo {
    std::vector<std::string> paramTypes;
    std::string retType; // empty = void
};
static FnTypeInfo parseFnType(const std::string& typeName) {
    // Strip "fn<" (3 chars) and ">" (1 char)
    std::string inner = typeName.substr(3, typeName.size() - 4);

    // Find the last ":" at angle-bracket depth 0 — that separates params from return type
    int32_t depth = 0;
    int32_t retSep = -1;
    for (int32_t i = 0; i < static_cast<int>(inner.size()); ++i) {
        if      (inner[i] == '<') { ++depth; }
        else if (inner[i] == '>') { --depth; }
        else if (inner[i] == ':' && depth == 0) { retSep = i; } else { /* no other case */ }
    }

    std::string paramStr = (retSep >= 0) ? inner.substr(0, retSep) : inner;
    FnTypeInfo info;
    info.retType = (retSep >= 0) ? inner.substr(retSep + 1) : "";

    // Split paramStr by "," at depth 0
    if (!paramStr.empty()) {
        depth = 0;
        std::string cur;
        auto push = [&]() {
            while (!cur.empty() && cur.front() == ' ') { cur.erase(cur.begin()); }
            while (!cur.empty() && cur.back()  == ' ') { cur.pop_back(); }
            if (!cur.empty()) { info.paramTypes.push_back(cur); }
            cur.clear();
        };
        for (char c : paramStr) {
            if      (c == '<') { ++depth; cur += c; }
            else if (c == '>') { --depth; cur += c; }
            else if (c == ',' && depth == 0) { push(); }
            else { cur += c; }
        }
        push();
    }
    return info;
}

// Signature-only resolution: walking receiver fields must not emit IR or evaluate
// the receiver a second time. Explicit parameter lists never contain implicit this.
Compiler::ResolvedCallSignature Compiler::resolveCallSignature(const std::string& name) {
    ResolvedCallSignature sig;
    auto ownsResult = [&](const std::string& type) {
        return ctx.isOwningReturnType(type) || ctx.isMemV3ContainerHandle(type)
            || ctx.isRefcountModel(type);
    };
    auto fromFunction = [&](CompilerContext::FunctionInfo* fi, bool method) {
        sig.valid = true;
        sig.function = fi;
        sig.returnType = fi->returnTypeName;
        sig.ownsReturn = fi->ownsReturn || ownsResult(sig.returnType);
        size_t start = method ? 1 : 0;
        for (size_t i = start; i < fi->argTypeNames.size(); ++i) {
            sig.parameterTypes.push_back(fi->argTypeNames[i]);
            sig.lifetimes.push_back(i < fi->argLifetimes.size() ? fi->argLifetimes[i] : "scope");
        }
    };
    if (auto* const fi = resolveFunction(name); fi != nullptr) { fromFunction(fi, false); return sig; }
    auto unwrap = [](std::string type) {
        if (type.size() > 5 && type.back() == '>') {
            size_t n = type.rfind("shared<", 0) == 0 ? 7
                : (type.rfind("ptr<", 0) == 0 || type.rfind("ref<", 0) == 0) ? 4 : 0;
            if (n != 0) { type = type.substr(n, type.size() - n - 1); }
        }
        return type;
    };
    size_t dot = name.find('.');
    std::string root = name.substr(0, dot);
    std::string type;
    if (root == "<" || root == "this") { type = ctx.currentClassKey(); }
    else if (auto* const sym = resolveVariable(root); sym != nullptr) { type = sym->typeName; } else { /* no other case */ }
    if (dot == std::string::npos) {
        if (type.rfind("fn<", 0) == 0 && type.back() == '>') {
            auto fn = parseFnType(type);
            sig.valid = true;
            sig.returnType = fn.retType;
            sig.parameterTypes = fn.paramTypes;
            sig.lifetimes.resize(fn.paramTypes.size(), "scope");
            sig.ownsReturn = ownsResult(sig.returnType);
        }
        return sig;
    }
    const size_t last = name.rfind('.');
    while (dot < last) {
        const size_t next = name.find('.', dot + 1);
        std::string field = name.substr(dot + 1, next - dot - 1);
        std::string cls = unwrap(type);
        type.clear();
        while (!cls.empty()) {
            auto ci = ctx.classes.find(cls);
            if (ci == ctx.classes.end()) { break; }
            auto mi = ci->second.members.find(field);
            if (mi != ci->second.members.end()) { type = mi->second.typeName; break; }
            cls = ci->second.parentName;
        }
        if (type.empty()) { return sig; }
        dot = next;
    }
    std::string cls = unwrap(type);
    std::string method = name.substr(last + 1);
    auto iface = ctx.interfaces.find(cls);
    if (iface != ctx.interfaces.end()) {
        for (const auto& m : iface->second.methods) { if (m.name == method) {
            sig.valid = true;
            sig.returnType = m.returnType;
            sig.ownsReturn = ownsResult(m.returnType);
            for (const auto& arg : m.args) { sig.parameterTypes.push_back(arg.second); }
            sig.lifetimes = m.argLifetimes;
            return sig;
        } }
    }
    while (!cls.empty()) {
        auto ci = ctx.classes.find(cls);
        if (ci == ctx.classes.end()) { break; }
        auto fi = ctx.functions.find(cls + "_" + method);
        if (fi != ctx.functions.end()) { fromFunction(&fi->second, true); return sig; }
        cls = ci->second.parentName;
    }
    return sig;
}

bool Compiler::isCoownedArgument(const std::string& type) {
    return ctx.memV3 && (type == "string" || ctx.isMemV3ContainerHandle(type)
        || type.rfind("shared<", 0) == 0 || ctx.isRefcountModel(type));
}

// Type-only GL validation: do not evaluate borrowed upload expressions twice.
std::string Compiler::glOperandType(Expr* expression) {
    if (auto* const call = dynamic_cast<CallExpr*>(expression); call != nullptr) {
        auto signature = resolveCallSignature(call->functionName);
        if (signature.valid) { return signature.returnType; }
        if (call->functionName == "gl.create_vao") { return "gl_vao"; }
        if (call->functionName == "gl.create_buffer" || call->functionName == "gl.create_buffer_dynamic"
            || call->functionName == "gl.create_index_buffer") { return "gl_buffer"; }
        if (call->functionName == "gl.read_rgba8") { return "buffer<u8>"; }
        return "";
    }
    auto* const variable = dynamic_cast<VariableExpr*>(expression);
    if (variable == nullptr) { return ""; }
    return dottedPathType(variable->name);
}

// The declared type of `a`, `a.b.c`, `<.b` / `this.b`: the root symbol's type, then each
// member's declared type through the classes/models (inherited members included).  "" when
// a step is unknown.
std::string Compiler::dottedPathType(const std::string& name) {
    auto unwrap = [](std::string type) {
        if (type.rfind("ref<", 0) == 0 || type.rfind("ptr<", 0) == 0) {
            return type.substr(4, type.size() - 5);
        }
        if (type.rfind("shared<", 0) == 0) { return type.substr(7, type.size() - 8); }
        return type;
    };
    size_t dot = name.find('.');
    std::string root = name.substr(0, dot);
    std::string type;
    if (root == "<" || root == "this") { type = ctx.currentClassKey(); }
    else if (auto* const symbol = resolveVariable(root); symbol != nullptr) { type = symbol->typeName; } else { /* no other case */ }
    while (dot != std::string::npos) {
        const size_t next = name.find('.', dot + 1);
        std::string field = name.substr(dot + 1, next - dot - 1);
        std::string cls = unwrap(type);
        type.clear();
        while (!cls.empty()) {
            auto ci = ctx.classes.find(cls);
            if (ci == ctx.classes.end()) { break; }
            auto member = ci->second.members.find(field);
            if (member != ci->second.members.end()) { type = member->second.typeName; break; }
            cls = ci->second.parentName;
        }
        dot = next;
    }
    return type;
}

IRValue* Compiler::visitCall(CallExpr* call) {
    // spec/78 §4/§8: `{dispatch:[...]}` is a union cascade dispatch, not a function call.
    if (call->functionName == "dispatch") { return visitUnionDispatch(call); }
    // spec/04_1 §7a: a context type (ctx.floatLitTy) types the real literals of the expression
    // it belongs to — NOT the arguments of a call inside it.  A parameter carries its own type
    // and the math builtins take f32, so an f64 decl must not turn `math.sqrt(2.0)`'s argument
    // into an f64 constant.  A literal argument of an f64 parameter is rebuilt from its source
    // text in convertNumericArg instead.
    struct LitTyGuard {
        LitTyGuard(const LitTyGuard&) = delete;
        LitTyGuard& operator=(const LitTyGuard&) = delete;
        LitTyGuard(LitTyGuard&&) = delete;
        LitTyGuard& operator=(LitTyGuard&&) = delete;
        CompilerContext& ctxRef; llvm::Type* saved;
        LitTyGuard(CompilerContext& c, llvm::Type* argLitTy) : ctxRef(c), saved(c.floatLitTy) { c.floatLitTy = argLitTy; }
        ~LitTyGuard() { ctxRef.floatLitTy = saved; }
    };
    // Exception (spec/43_0 §7.1): the scalar math functions are overloaded on the width the
    // context asks for.  Where that is f64 they compute in f64, so their literal arguments are
    // built in f64 too — otherwise `decl: [v, f64, { call: [math.log, 2.718281828459045] }]`
    // took the logarithm of the f32-rounded 2.71828174591064.
    static const std::unordered_set<std::string> kWideScalarMath = {
        "math.sin", "math.cos", "math.tan", "math.asin", "math.acos", "math.sqrt", "math.exp",
        "math.log", "math.log2", "math.floor", "math.ceil", "math.round", "math.abs",
        "math.atan2", "math.pow", "math.fmod", "math.to_radians", "math.to_degrees", "math.fract",
    };
    const bool wideMathCall = ctx.floatResultTy != nullptr && ctx.floatResultTy->isDoubleTy() &&
                              kWideScalarMath.count(call->functionName) > 0;
    LitTyGuard litTyGuard(ctx, wideMathCall ? ctx.floatResultTy : nullptr);
    std::string funcName = call->functionName;
    if (funcName == "gl.draw_elements_instanced" && call->args.size() == 3) {
        auto* const literal = dynamic_cast<LiteralExpr*>(call->args[0].get());
        const bool nullLiteral = literal != nullptr && literal->value == "null";
        if (nullLiteral ? false : (glOperandType(call->args[0].get()) != "gl_vao")) {
            LOG_ERROR(ctx.fmtLoc() + "gl.draw_elements_instanced: expected gl_vao");
            return nullptr;
        }
    }

    // ── __builtin_tolerance(a, b, eps) → i1: |a - b| <= eps ──────────────
    if (funcName == "__builtin_tolerance" && call->args.size() == 3) {
        IRValue* const aVal = visitExpression(call->args[0].get());
        IRValue* const bVal = visitExpression(call->args[1].get());
        IRValue* const epsVal = visitExpression(call->args[2].get());
        if (aVal == nullptr || bVal == nullptr || epsVal == nullptr) { return nullptr; }
        llvm::Value* a = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(aVal));
        llvm::Value* b = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(bVal));
        llvm::Value* eps = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(epsVal));
        // Promote to float if needed
        auto toF32 = [&](llvm::Value* v) -> llvm::Value* {
            if (v->getType()->isFloatTy()) { return v; }
            if (v->getType()->isDoubleTy()) { return ctx.builder.CreateFPTrunc(v, ctx.builder.getFloatTy()); }
            if (v->getType()->isIntegerTy()) { return ctx.builder.CreateSIToFP(v, ctx.builder.getFloatTy()); }
            return v;
        };
        a = toF32(a); b = toF32(b); eps = toF32(eps);
        // |a - b| <= eps  →  fabs(a-b) <= eps
        llvm::Value* const diff = ctx.builder.CreateFSub(a, b, "tol_diff");
        // fabs via: diff >= 0 ? diff : -diff
        llvm::Value* const neg = ctx.builder.CreateFNeg(diff, "tol_neg");
        llvm::Value* const isPos = ctx.builder.CreateFCmpOGE(diff, llvm::ConstantFP::get(ctx.builder.getFloatTy(), 0.0));
        llvm::Value* const absDiff = ctx.builder.CreateSelect(isPos, diff, neg, "tol_abs");
        llvm::Value* const cmp = ctx.builder.CreateFCmpOLE(absDiff, eps, "tol_cmp");
        return ctx.ir_gen->wrap(cmp);
    }

    // Normalize <. self-reference to this. (same as visitVariable)
    if (funcName.find("<.") == 0) {
        funcName = "this." + funcName.substr(2);
    }
    const size_t dotPos = funcName.find('.');

    // A fully qualified call to a user function (`my.math.add`, from an
    // imported namespace) is a plain free-function call: route it through the
    // normal call path below so it gets argument coercion (list/map/model args
    // passed by reference), the hot-reload fptable, invoke-inside-try and the
    // spec/61 caller-move handling.  The dotted branch's FQN fallback used to
    // emit a raw call with none of these, which produced invalid IR for
    // by-reference arguments (`call @ns.f(%list_string %v)` vs `ptr` param).
    bool isUserFqnCall = false;
    if (dotPos != std::string::npos) {
        std::string fqBase = funcName.substr(0, dotPos);
        bool unknown_base = ctx.namespaces.count(fqBase) == 0;
        if (unknown_base) { unknown_base = resolveVariable(fqBase) == nullptr; }
        if (unknown_base) {
            CompilerContext::FunctionInfo* const fqInfo = resolveFunction(funcName);
            isUserFqnCall = fqInfo != nullptr && fqInfo->func != nullptr;
        }
    }

    // Check for lazy-evaluated method arguments before typical eager evaluation
    if (dotPos != std::string::npos && !isUserFqnCall) {
        const size_t lastDotPos = funcName.rfind('.');
        std::string baseName = funcName.substr(0, dotPos);
        std::string methodName = funcName.substr(dotPos + 1);

        // Prefer the deepest receiver split for chained receivers such as:
        //   root.nodes.len
        //   root.nodes-0.stats.cost.get
        // This reuses the existing recursive property/write resolver instead
        // of adding another ad hoc chain parser in the call path.
        if (lastDotPos != std::string::npos && lastDotPos > 0) {
            std::string receiverExpr = funcName.substr(0, lastDotPos);
            std::string finalMethod  = funcName.substr(lastDotPos + 1);

            const size_t recvSep = receiverExpr.find_first_of(".-");
            std::string receiverBase = (recvSep == std::string::npos)
                ? receiverExpr
                : receiverExpr.substr(0, recvSep);

            Symbol* const receiverSym = resolveVariable(receiverBase);
            if (receiverSym != nullptr) {
                if (recvSep == std::string::npos) {
                    return visitObjectMethodCall(receiverExpr, finalMethod, receiverSym, call);
                }

                std::string receiverPath = receiverExpr.substr(recvSep + 1);
                // spec/58 §12.2: `x.<export>.<method>` where x (or a member on the way)
                // is a group-interface value — reach the export through its accessor.
                if (receiverExpr[recvSep] == '.') {
                    std::vector<std::string> segs;
                    { size_t st = 0; size_t dp = receiverPath.find('.'); while (dp != std::string::npos) { segs.push_back(receiverPath.substr(st, dp - st)); st = dp + 1; dp = receiverPath.find('.', st); } segs.push_back(receiverPath.substr(st)); }
                    // Static walk: which segment's value is a group interface?
                    std::string ty = receiverSym->typeName;
                    int32_t giAt = groupInterfaceOf(ty).empty() ? -2 : -1;   // -1 = the base itself
                    for (int32_t k = 0; giAt == -2 && k + 1 < static_cast<int>(segs.size()); ++k) {
                        std::string cls = ty;
                        if ((cls.rfind("ptr<", 0) == 0 || cls.rfind("ref<", 0) == 0) && cls.back() == '>') { cls = cls.substr(4, cls.size() - 5); }
                        std::string key = ctx.classes.count(cls) != 0 ? cls : ctx.qualify(cls);
                        auto cit = ctx.classes.find(key);
                        if (cit == ctx.classes.end() || cit->second.members.count(segs[k]) == 0) { break; }
                        ty = cit->second.members[segs[k]].typeName;
                        if (!groupInterfaceOf(ty).empty()) { giAt = k; }
                    }
                    if (giAt != -2) {
                        std::string gq = groupInterfaceOf(ty);
                        Symbol giSym;
                        if (giAt == -1) { giSym = *receiverSym; }
                        else {
                            std::string prefix = segs[0];
                            for (int32_t k = 1; k <= giAt; ++k) { prefix += "." + segs[k]; }
                            std::string ptyName;
                            IRValue* const slot = resolvePropertyWritePtr(receiverSym, prefix, ptyName);
                            if (slot == nullptr) { return nullptr; }
                            giSym.typeName = ptyName;
                            giSym.ir_alloca_inst = slot;
                            if (llvm::Type* const pt = ctx.getLLVMType(ptyName); pt != nullptr) {
                                giSym.ir_element_type = ctx.ir_gen->wrapType(pt);
                                giSym.element_type = pt;
                            }
                        }
                        const std::string& exp = segs[giAt + 1];
                        if (giAt + 2 < static_cast<int>(segs.size())) {
                            std::string iface;
                            for (const auto& e : ctx.groupInterfaces[gq].exports) { if (e.first == exp) { iface = e.second; } }
                            if (!iface.empty()) {
                                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "'" + exp + "' of group interface '" + gq +
                                          "' is an interface ('" + iface + "'): call one of its methods, x." + exp + ".<method>.");
                                return nullptr;
                            }
                        }
                        std::string ifaceType;
                        IRValue* const ev = emitGroupExport(&giSym, gq, exp, call, ifaceType);
                        if (ev == nullptr) { return nullptr; }
                        llvm::Value* const evRaw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(ev));
                        llvm::Value* const tmp = ctx.createEntryAlloca(evRaw->getType(), "gi_export");
                        static_cast<void>(ctx.builder.CreateStore(evRaw, tmp));
                        Symbol exSym;
                        exSym.typeName = ifaceType;
                        exSym.ir_alloca_inst = ctx.ir_gen->wrap(tmp);
                        exSym.ir_element_type = ctx.ir_gen->wrapType(evRaw->getType());
                        exSym.element_type = evRaw->getType();
                        return visitObjectMethodCall("gi_export", finalMethod, &exSym, call);
                    }
                }
                std::string recvTypeName;
                IRValue* const receiverPtr = resolvePropertyWritePtr(receiverSym, receiverPath, recvTypeName);
                if (receiverPtr != nullptr) {
                    Symbol fieldSym;
                    fieldSym.typeName = recvTypeName;
                    fieldSym.ir_alloca_inst = receiverPtr;

                    llvm::Type* const recvTy = ctx.getLLVMType(recvTypeName);
                    if (recvTy != nullptr) {
                        fieldSym.ir_element_type = ctx.ir_gen->wrapType(recvTy);
                        fieldSym.element_type = recvTy;
                    }
                    return visitObjectMethodCall(receiverExpr, finalMethod, &fieldSym, call);
                }
            }
        }
        
        Symbol* const sym = resolveVariable(baseName);
        if (sym != nullptr) {
            return visitObjectMethodCall(baseName, methodName, sym, call);
        }
        
        // sys.serialize / sys.deserialize / sys.bundle need arg type info — intercept before eager eval
        if (baseName == "sys" && (methodName == "serialize" || methodName == "deserialize")) {
            return visitSysSerializeCall(methodName, call);
        }
        if (baseName == "sys" && methodName == "clone") {
            return visitSysCloneCall(call);
        }
        if (baseName == "sys" && methodName == "copy") {
            // spec/61 §5.1: shallow copy. list<T> copies are intercepted at the decl (handle
            // path); for other types a shallow copy of a value with only shared/immutable
            // referents coincides with the deep-copy machinery, so route there for now.
            return visitSysCloneCall(call);
        }
        if (baseName == "sys" && methodName == "bundle") {
            return visitSysBundleCall(call);
        }
        if (baseName == "sys" && methodName == "exec") {
            return visitSysExecCall(call);
        }
        if (baseName == "sys" && methodName == "code_from") {
            return visitSysCodeFromCall(call);
        }
        if (baseName == "sys" && methodName == "lib_load") {
            // spec/29_2 §15: compile the library ONCE; later sys.exec calls
            // only get its declarations.
            auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
            auto* const i32 = ctx.builder.getInt32Ty();
            if (call->args.empty()) { return ctx.ir_gen->getInt32(-2); }
            llvm::Value* const codeV = static_cast<llvm::Value*>(
                ctx.ir_gen->unwrap(visitExpression(call->args[0].get())));
            llvm::Function* const fn = ctx.getFunction("aiml_lib_load", i32, {i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(fn, {codeV}, "lib_load"));
        }
        if (baseName == "sys" && methodName == "arg_dump") {
            return visitSysArgDumpCall(call);
        }

        // db.run_system — ECS system loop, intercept before eager arg eval
        if (baseName == "db" && methodName == "run_system") {
            return visitDbRunSystem(call);
        }

        // Pre-parse db namespace option bags before arg eval.
        // Supports both DictLiteralExpr (from nodeToExpr path) and UnaryExpr
        // (from event-based ExpressionBuilder: {key: val} → UnaryExpr(key, val)).
        ctx.dbOpenPersist      = false;
        ctx.dbOpenIndexDump    = false;
        ctx.dbOpenColumnLayout = false;
        ctx.dbOpenBasePathVal  = nullptr;
        ctx.dbQueryStoreType   = "";
        ctx.dbQueryWhere       = "";
        ctx.dbQueryOrderBy     = "";
        ctx.dbQueryOrderDir    = 0;
        ctx.dbQueryLimit       = -1;
        ctx.dbQueryOffset      = 0;
        if (baseName == "db") {
            // For db.query: capture the store argument's type so order_by can look up field offsets.
            if (methodName == "query" && !call->args.empty()) {
                if (auto* const var = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); var != nullptr) {
                    // A CLASS MEMBER (`<.laden`) is a VariableExpr too,
                    // but resolveVariable does not know it -- the type stayed empty,
                    // and so neither `order_by` nor the store check
                    // below noticed.  That is why the member is looked at first, then the
                    // symbol (spec/31 §4.1).
                    std::string field;
                    if (var->name.rfind("<.", 0) == 0)         { field = var->name.substr(2); }
                    else if (var->name.rfind("this.", 0) == 0) { field = var->name.substr(5); } else {
                        // No other case.
                    }
                    if (!field.empty() && field.find('.') == std::string::npos) {
                        std::string cls = ctx.currentClassName;
                        if (Symbol* const th = resolveVariable("this"); th != nullptr) {
                            cls = th->typeName;
                            if ((cls.rfind("ref<", 0) == 0 || cls.rfind("ptr<", 0) == 0) && cls.back() == '>') {
                                cls = cls.substr(4, cls.size() - 5);
                            }
                        }
                        auto cit = ctx.classes.find(cls);
                        if (cit != ctx.classes.end()) {
                            auto mit = cit->second.members.find(field);
                            if (mit != cit->second.members.end()) {
                                ctx.dbQueryStoreType = mit->second.typeName;
                            }
                        }
                    }
                    if (ctx.dbQueryStoreType.empty()) {
                        Symbol* const storeSym = resolveVariable(var->name);
                        if (storeSym != nullptr) { ctx.dbQueryStoreType = storeSym->typeName; }
                    }
                }
            }
            // Helper: apply a single key=value option pair
            auto applyDbOpt = [&](const std::string& key, const std::string& val) {
                if      (key == "persist"  && val == "true")  { ctx.dbOpenPersist = true; }
                else if (key == "index_dump" && val == "true") { ctx.dbOpenIndexDump = true; }
                else if (key == "layout"   && val == "column") { ctx.dbOpenColumnLayout = true; }
                else if (key == "where")    { ctx.dbQueryWhere   = val; }
                else if (key == "order_by") { ctx.dbQueryOrderBy = val; }
                else if (key == "dir")      { ctx.dbQueryOrderDir = (val == "desc") ? 1 : 0; }
                else if (key == "limit")  { try { ctx.dbQueryLimit  = std::stoi(val); } catch (...) {} }
                else if (key == "offset") { try { ctx.dbQueryOffset = std::stoi(val); } catch (...) {} } else {
                    // No other case.
                }
            };
            for (size_t i = 1; i < call->args.size(); i++) {
                if (auto* const d = dynamic_cast<AIML::AST::DictLiteralExpr*>(call->args[i].get()); d != nullptr) {
                    // nodeToExpr path: unrecognized map → DictLiteralExpr
                    for (auto& [k, v] : d->entries) {
                        if (k == "path") {
                            // v may be a variable name (e.g. path: db_path) or a literal string
                            Symbol* const pathSym = resolveVariable(v);
                            if (pathSym != nullptr) {
                                // Evaluate v as a variable expression to get the runtime i8* value
                                VariableExpr tmp(v);
                                IRValue* const pv = visitExpression(&tmp);
                                if (pv != nullptr) { ctx.dbOpenBasePathVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(pv)); }
                            } else {
                                ctx.dbOpenBasePathVal = ctx.builder.CreateGlobalString(v);
                            }
                        } else {
                            applyDbOpt(k, v);
                        }
                    }
                } else if (auto* const u = dynamic_cast<AIML::AST::UnaryExpr*>(call->args[i].get()); u != nullptr) {
                    // ExpressionBuilder path: {key: val} → UnaryExpr(key, LiteralExpr/VariableExpr)
                    if (u->op == "path") {
                        // Evaluate operand as expression to get the runtime i8* value
                        IRValue* const pv = visitExpression(u->operand.get());
                        if (pv != nullptr) { ctx.dbOpenBasePathVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(pv)); }
                    } else {
                        std::string val;
                        if (auto* const lit  = dynamic_cast<AIML::AST::LiteralExpr*>(u->operand.get()); lit != nullptr) {
                            val = lit->value;
                        }
                        else if (auto* const var = dynamic_cast<AIML::AST::VariableExpr*>(u->operand.get()); var != nullptr) {
                            val = var->name;
                        } else {
                            // no other case
                        }
                        if (!val.empty()) { applyDbOpt(u->op, val); }
                    }
                } else {
                    // No other case.
                }
            }
            // spec/31 §6.2.1: without a WAL there are no offsets a dump
            // could point to.  This is noticed here and not only at runtime,
            // otherwise the caller believes he has the gain.
            if (ctx.dbOpenIndexDump && !ctx.dbOpenPersist)
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "db." + methodName
                    + ": index_dump: true needs persist: true (spec/31 §6.2.1)");
        }

        // spec/23 §5.1: sys.exe option bag — bools are compile-time literals, the rest expressions.
        static const std::set<std::string> kExeOpts = {
            "cwd","env","shell","timeout","capture","stdin","stdout","stderr","detach","status_file"};
        ctx.exeOpts = CompilerContext::ExeOptions();
        ctx.exeOptsModelArg = nullptr;
        if (baseName == "sys" && methodName == "exe") {
            auto applyExeOpt = [&](const std::string& key, Expr* valExpr, const std::string& raw) {
                if (kExeOpts.count(key) == 0) {
                    LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "sys.exe: unknown option '" + key
                        + "' (cwd, env, shell, timeout, capture, stdin, stdout, stderr, detach, status_file — spec/23 §5.1)");
                    return;
                }
                if (key == "shell" || key == "capture" || key == "detach") {
                    std::string lit = raw;
                    if (valExpr != nullptr) {
                        auto* le = dynamic_cast<LiteralExpr*>(valExpr);
                        lit = le != nullptr ? le->value : "";
                    }
                    if (lit != "true" && lit != "false") {
                        LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "sys.exe: option '" + key + "' must be a literal true/false (spec/23 §5.1)");
                        return;
                    }
                    bool on = lit == "true";
                    if (key == "shell") { ctx.exeOpts.shell = on; ctx.exeOpts.shellSet = true; }
                    else if (key == "capture") { ctx.exeOpts.capture = on; ctx.exeOpts.captureSet = true; }
                    else { ctx.exeOpts.detach = on; ctx.exeOpts.detachSet = true; }
                    return;
                }
                llvm::Value* v = nullptr;
                if (valExpr != nullptr) {
                    if (IRValue* iv = visitExpression(valExpr); iv != nullptr) { v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(iv)); }
                } else if (resolveVariable(raw) != nullptr) {
                    VariableExpr tmp(raw);
                    if (IRValue* iv = visitExpression(&tmp); iv != nullptr) { v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(iv)); }
                } else if (key == "timeout") {
                    try { v = ctx.builder.getInt32(std::stoi(raw)); } catch (...) {}
                } else if (key != "env") {
                    v = ctx.builder.CreateGlobalString(raw);
                } else {
                    // No other case.
                }
                if (v == nullptr) {
                    LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "sys.exe: cannot evaluate option '" + key + "'");
                    return;
                }
                if (key == "env" && v->getType()->isStructTy()) {
                    llvm::AllocaInst* tmp = ctx.createEntryAlloca(v->getType());
                    static_cast<void>(ctx.builder.CreateStore(v, tmp));
                    v = tmp;
                }
                if (key == "timeout" && v->getType()->isIntegerTy() && !v->getType()->isIntegerTy(32)) {
                    v = ctx.builder.CreateIntCast(v, ctx.builder.getInt32Ty(), true);
                }
                if (key == "cwd") { ctx.exeOpts.cwd = v; }
                else if (key == "env") { ctx.exeOpts.env = v; }
                else if (key == "timeout") { ctx.exeOpts.timeout = v; }
                else if (key == "stdin") { ctx.exeOpts.stdinPath = v; }
                else if (key == "stdout") { ctx.exeOpts.stdoutPath = v; }
                else if (key == "stderr") { ctx.exeOpts.stderrPath = v; }
                else { ctx.exeOpts.statusFile = v; }
            };
            // spec/62 F62-27: an ExeOptions value among the arguments — or, when the call
            // has none, the step's exec_defaults in scope (F62-61).  The literal options
            // below override it field by field.
            Expr* modelArg = nullptr;
            for (size_t i = 1; i < call->args.size(); i++) {
                Expr* const a = call->args[i].get();
                if ((dynamic_cast<AIML::AST::DictLiteralExpr*>(a)) != nullptr || (dynamic_cast<AIML::AST::UnaryExpr*>(a)) != nullptr) { continue; }
                const std::string at = declaredTypeOfExpr(a);
                if (at == "ExeOptions" || at == "ptr<ExeOptions>" || at == "ref<ExeOptions>") { modelArg = a; }
            }
            std::unique_ptr<VariableExpr> defaultsVar;
            bool use_defaults = modelArg == nullptr && ctx.classes.count("ExeOptions") != 0;
            if (use_defaults) { use_defaults = resolveVariable("__exec_defaults") != nullptr; }
            if (use_defaults) {
                defaultsVar = std::make_unique<VariableExpr>("__exec_defaults");
                modelArg = defaultsVar.get();
            }
            if (modelArg != nullptr) {
                if (IRValue* const mv = visitExpression(modelArg); mv != nullptr) {
                    llvm::Value* v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(mv));
                    if (v->getType()->isStructTy()) {
                        llvm::AllocaInst* const tmp = ctx.createEntryAlloca(v->getType());
                        static_cast<void>(ctx.builder.CreateStore(v, tmp));
                        v = tmp;
                    }
                    if (v->getType()->isPointerTy()) { ctx.exeOpts.model = v; }
                }
            }
            ctx.exeOptsModelArg = modelArg;
            for (size_t i = 1; i < call->args.size(); i++) {
                if (auto* const d = dynamic_cast<AIML::AST::DictLiteralExpr*>(call->args[i].get()); d != nullptr) {
                    if (!d->entriesExpr.empty()) {
                        for (auto& [k, e] : d->entriesExpr) { applyExeOpt(k, e.get(), ""); }
                    }
                    else {
                        for (auto& [k, v] : d->entries) { applyExeOpt(k, nullptr, v); }
                    }
                } else if (auto* const u = dynamic_cast<AIML::AST::UnaryExpr*>(call->args[i].get()); u != nullptr) {
                    if (kExeOpts.count(u->op) != 0) { applyExeOpt(u->op, u->operand.get(), ""); }
                } else {
                    // no other case
                }
            }
            if (ctx.exeOpts.model == nullptr && ctx.exeOpts.capture && ctx.exeOpts.detach)
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "sys.exe: capture: true cannot be combined with detach: true "
                    "(a detached process outlives its pipes — redirect with stdout/stderr, spec/23 §5.4)");
            if (ctx.exeOpts.model == nullptr && ctx.exeOpts.statusFile != nullptr && !ctx.exeOpts.detach)
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "sys.exe: status_file requires detach: true (spec/23 §5.4)");
        }

        // Eagerly evaluate arguments; skip option bags (DictLiteralExpr or db UnaryExpr options).
        static const std::set<std::string> kDbOpts = {
            "persist","index_dump","layout","where","order_by","dir","limit","offset","path"};
        std::vector<IRValue*> argVals;
        for (auto& arg : call->args) {
            if ((dynamic_cast<AIML::AST::DictLiteralExpr*>(arg.get())) != nullptr) { continue; }
            if (baseName == "db") {
                if (auto* const u = dynamic_cast<AIML::AST::UnaryExpr*>(arg.get()); u != nullptr) {
                    if (kDbOpts.count(u->op) != 0) { continue; }
                }
            }
            if (baseName == "sys" && methodName == "exe") {
                if (auto* const u = dynamic_cast<AIML::AST::UnaryExpr*>(arg.get()); u != nullptr) {
                    if (kExeOpts.count(u->op) != 0) { continue; }
                }
                if (arg.get() == ctx.exeOptsModelArg) { continue; }   // already in exeOpts.model
            }
            IRValue* const val = visitExpression(arg.get());
            if (val != nullptr) {
                argVals.push_back(val);
                if (baseName == "gl" && (methodName == "draw_elements_instanced"
                    || methodName == "create_buffer" || methodName == "create_buffer_dynamic"
                    || methodName == "create_index_buffer")) { trackCallArgument(arg.get(), val); }
            } else { return ctx.ir_gen->getInt32(0); }
        }

        // Spec 46: inject source location as hidden 2nd argument for log.* calls
        if (baseName == "log" && methodName != "set_level" && methodName != "set_file") {
            std::string loc = ctx.currentSourceFile;
            if (call->sourceNode.IsDefined() && call->sourceNode.Mark().line >= 0) {
                loc += ":" + std::to_string(call->sourceNode.Mark().line + 1);
            }
            else {
                loc += ":?";
            }
            llvm::Value* const locStr = ctx.builder.CreateGlobalString(loc, "log_loc");
            argVals.push_back(ctx.ir_gen->wrap(locStr));
        }

        // Dispatch any registered namespace (sys, io, time, path, and future ones)
        if (ctx.namespaces.count(baseName) != 0) {
            {   // spec/71 §8: retired namespace functions name their replacement.
                std::string repl = aiml::vocab::retiredFunction(baseName, methodName);
                if (!repl.empty()) {
                    LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                              aiml::vocab::retiredMessage(baseName + "." + methodName, repl));
                    return ctx.ir_gen->getInt32(0);
                }
            }
            // spec/62 §10.2 / F62-102: record WHICH builtin this
            // body calls.  The purity check happens at bundling time, i.e.
            // later — this is the only place where namespace,
            // function, location AND a constant first argument are all
            // available together (F62-19 vs F62-20 hinges on exactly the last).
            if (!ctx.bundleTrackingTarget.empty() &&
                ctx.functions.count(ctx.bundleTrackingTarget) != 0) {
                CompilerContext::FunctionInfo::BuiltinUse use;
                use.ns  = baseName;
                use.fn  = methodName;
                use.loc = ctx.fmtLoc(call->sourceNode);
                if (!call->args.empty()) {
                    if (auto* const lit = dynamic_cast<LiteralExpr*>(call->args[0].get()); lit != nullptr) {
                        use.firstArgIsLiteral = true;
                        use.firstArgLiteral   = lit->value;
                    }
                }
                ctx.functions[ctx.bundleTrackingTarget].referencedBuiltins.push_back(use);
            }
            // spec/65 F65-35/F65-12: builtins are closed from the ground up.  Only
            // what really IS a builtin namespace is checked — a user's
            // namespace passes through here untouched.
            const bool builtinNs = aiml::clearance::restricted() && ctx.namespaces.count(baseName) != 0;
            if (builtinNs ? !aiml::clearance::builtinReachable(baseName, methodName) : false) {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                          "clearance-builtin: `" + baseName + "." + methodName +
                          "` is not reachable for this session (clearance " +
                          std::to_string(aiml::clearance::sessionClearance()) +
                          ", Level " + std::to_string(aiml::clearance::builtinLevel(baseName, methodName)) +
                          ").  Builtins are closed from the ground up; the host opens them "
                          "explicitly (spec/65 F65-35).");
            }
            // spec/23 §5.1: `sys.exe` takes argv as `list<string>`.  A string as
            // the first argument is an `i8*` in LLVM as well and therefore slipped through
            // the builtin's pointer switch; the runtime read it as a `GenericList*`
            // and crashed (SIGSEGV, measured 2026-10-16).  Better to fail loudly.
            //
            // What is statically known is checked: a literal is never a list
            // (list literals only exist as `decl` initialisers, spec/10), and for
            // a variable the declared type is in the symbol.  A compound
            // expression stays unchecked — better no diagnostic than a
            // wrong one.
            if (baseName == "sys" && methodName == "exe" && !call->args.empty()) {
                std::string arg_type;
                if ((dynamic_cast<AIML::AST::LiteralExpr*>(call->args[0].get())) != nullptr) {
                    arg_type = "Literal";
                } else if (auto* const argv_var =
                               dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); argv_var != nullptr) {
                    if (Symbol* const argv_sym = resolveVariable(argv_var->name); argv_sym != nullptr) {
                        arg_type = argv_sym->typeName;
                    }
                } else {
                    // No other case.
                }
                if (!arg_type.empty() && arg_type.rfind("list<", 0) != 0) {
                    LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                              "sys.exe expects argv as `list<string>` (spec/23 §5.1), "
                              "got: '" + arg_type + "'.  A string is a pointer "
                              "too and would be read as a list at runtime — crash. "
                              "Correct: `decl: [argv, list<string>, [\"prog\", \"arg\"]]` and "
                              "then `call: [sys.exe, argv]`.");
                }
            }
            // spec/68: under memV3 a call that returns buffer<u8> yields a buffer
            // HANDLE (pointer), a buffer variable a loaded buffer VALUE.  The bytes/
            // hash builtins read (data, len) from a value — a handle would be taken
            // for a C string.  Load the value here and release the temporary handle
            // after the call (the builtins copy what they keep).
            std::vector<llvm::Value*> bufTempHandles;
            if (ctx.memV3 && (baseName == "bytes" || baseName == "hash" || baseName == "fsmeta")) {
                for (size_t ai = 0; ai < call->args.size() && ai < argVals.size(); ++ai) {
                    if (argVals[ai] == nullptr) { continue; }
                    llvm::Value* const hv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[ai]));
                    if (!hv->getType()->isPointerTy()) { continue; }
                    auto* const inner = dynamic_cast<AIML::AST::CallExpr*>(call->args[ai].get());
                    if (inner == nullptr) {
                        // A buffer member (`<.data`) or field reaches here as its handle too:
                        // borrow it — load the value, nothing to release.
                        std::string argTy = declaredTypeOfExpr(call->args[ai].get());
                        if (argTy.empty()) {
                            // `<.field` / `this.field`: the member's declared type in the current class
                            if (auto* const ve = dynamic_cast<AIML::AST::VariableExpr*>(call->args[ai].get()); ve != nullptr) {
                                std::string field;
                                if (ve->name.rfind("<.", 0) == 0) { field = ve->name.substr(2); }
                                else if (ve->name.rfind("this.", 0) == 0) { field = ve->name.substr(5); } else {
                                    // No other case.
                                }
                                // the instance behind `<` is the `this` argument (namespace-qualified type)
                                std::string cls = ctx.currentClassName;
                                if (Symbol* const th = resolveVariable("this"); th != nullptr) {
                                    cls = th->typeName;
                                    if ((cls.rfind("ref<", 0) == 0 || cls.rfind("ptr<", 0) == 0) && cls.back() == '>') {
                                        cls = cls.substr(4, cls.size() - 5);
                                    }
                                }
                                auto cit = ctx.classes.find(cls);
                                if (!field.empty() && field.find('.') == std::string::npos && cit != ctx.classes.end()) {
                                    auto mit = cit->second.members.find(field);
                                    if (mit != cit->second.members.end()) { argTy = mit->second.typeName; }
                                }
                            }
                        }
                        if (argTy.rfind("buffer", 0) == 0) {
                            argVals[ai] = ctx.ir_gen->wrap(ctx.builder.CreateLoad(ctx.getLLVMType("buffer"), hv, "buf_member_val"));
                        }
                        continue;
                    }
                    bool isBuf = CompilerContext::isFreshBufferBuiltin(inner->functionName);
                    if (!isBuf) {
                        auto sig = resolveCallSignature(inner->functionName);
                        isBuf = sig.valid && sig.returnType.rfind("buffer", 0) == 0;
                    }
                    if (!isBuf) { continue; }
                    argVals[ai] = ctx.ir_gen->wrap(ctx.builder.CreateLoad(ctx.getLLVMType("buffer"), hv, "buf_arg_val"));
                    bufTempHandles.push_back(hv);
                }
            }
            AIML::AST::CallExpr* const prevCall = ctx.currentCall;
            ctx.currentCall = call;
            IRValue* const sysResult = visitSysNamespaceCall(baseName, methodName, argVals);
            ctx.currentCall = prevCall;
            for (llvm::Value* hv : bufTempHandles) {
                llvm::Type* const i8pt = ctx.builder.getInt8Ty()->getPointerTo();
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_buffer_handle_release", ctx.builder.getVoidTy(), {i8pt}), {hv}));
            }
            if (baseName == "gl" && (methodName == "draw_elements_instanced"
                || methodName == "create_buffer" || methodName == "create_buffer_dynamic"
                || methodName == "create_index_buffer")) { finishCallArguments(call, argVals); }
            // spec/60 §3: yaml.free on a local is an early release — null it so the scope release is a no-op
            if (sysResult != nullptr && baseName == "yaml" && methodName == "free" && !call->args.empty()) {
                if (auto* const fv = dynamic_cast<VariableExpr*>(call->args[0].get()); fv != nullptr) {
                    if (fv->name.find('.') == std::string::npos) {
                        if (Symbol* const fs = resolveVariable(fv->name); fs != nullptr) {
                            llvm::Value* const slot = (fs->ir_alloca_inst != nullptr)
                                ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(fs->ir_alloca_inst)) : fs->alloca_inst;
                            auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                            if (slot != nullptr) { static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(i8p), slot)); }
                        }
                    }
                }
            }
            if (sysResult != nullptr) { return sysResult; }
        }
        // For standard compilation, we just emit a call to their mangled C names.
        std::string mangledSys = baseName + "_" + methodName;
        if (ctx.module().getFunction(mangledSys) != nullptr) {
             return ctx.ir_gen->createCall(mangledSys, argVals, "call_sys");
        }
        
        // FQN Fallback (e.g. my.math.add)
        CompilerContext::FunctionInfo* const fInfo = resolveFunction(funcName);
        llvm::Function* const f = fInfo != nullptr ? fInfo->func : ctx.module().getFunction(funcName);
        if (f != nullptr) {
            std::vector<llvm::Value*> finalArgs;
            for (size_t i = 0; i < argVals.size(); ++i) {
                 finalArgs.push_back(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[i])));
            }
            LOG_DEBUG("Call Result Ty: " + std::to_string(f->getReturnType()->getTypeID()));
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, finalArgs));
        }
        
        LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Unknown method or namespace function: " + funcName);
        return ctx.ir_gen->getInt32(0);
    }

    // Eagerly evaluate arguments for system functions and standard functions
    const auto callSignature = resolveCallSignature(funcName);
    std::vector<IRValue*> argVals;
    for (size_t i = 0; i < call->args.size(); ++i) {
        // spec/10: a list literal as an argument needs the parameter type — only that way is `[]`
        // typeable (backlog item 3).  The hint applies to exactly this argument.
        const bool isListLit = dynamic_cast<AIML::AST::BufferLiteralExpr*>(call->args[i].get()) != nullptr;
        if (isListLit && i < callSignature.parameterTypes.size()) {
            ctx.listLiteralArgType = callSignature.parameterTypes[i];
        }
        IRValue* const val = visitExpression(call->args[i].get());
        if (isListLit) { ctx.listLiteralArgType.clear(); }
        if (val != nullptr) {
            argVals.push_back(val);
            if (callSignature.valid) { trackCallArgument(call->args[i].get(), val); }
        } else {
            LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Failed to evaluate argument " + std::to_string(i) + " for call to: " + funcName);
            return ctx.ir_gen->getInt32(0);
        }
    }

    // System Call Hook (Print)
    if (funcName == "print") {
         std::vector<IRValue*> printArgs;
         std::string formatStr = "";
         
         // spec/09 §print: a call argument must return string; other results go through "${…}".
         for (size_t i = 0; i < call->args.size(); ++i) {
             auto* const argCall = dynamic_cast<CallExpr*>(call->args[i].get());
             if (argCall == nullptr) { continue; }
             auto argSig = resolveCallSignature(argCall->functionName);
             IRValue* got = i < argVals.size() ? argVals[i] : nullptr;
             const bool isString = argSig.valid
                 ? argSig.returnType == "string"
                 : ((got != nullptr) ? static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(got->getType()))->isPointerTy() : false);
             if (!isString) {
                 std::string what = argSig.valid ? (argSig.returnType.empty() ? "no value" : "'" + argSig.returnType + "'") : "a non-string value";
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "print: call '" + argCall->functionName + "' returns " + what
                     + ", not string; interpolate it instead: \"${ { call: [...] } }\" (spec/09 §print)");
             }
         }
         // Build format string and arguments list
         for (size_t i = 0; i < argVals.size(); ++i) {
             IRValue* argVal = argVals[i];
             llvm::Type* const argTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(argVal->getType()));
             
             if (argTy->isPointerTy()) {
                 formatStr += "%s";
                 
                 // Null pointer guard
                 llvm::Value* const rawVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVal));
                 llvm::Value* const isNull = ctx.builder.CreateIsNull(rawVal, "print_null_check");
                 llvm::Value* const emptyStr = ctx.builder.CreateGlobalString("(null)", "print_null_str");
                 llvm::Value* const safeStr = ctx.builder.CreateSelect(isNull, emptyStr, rawVal, "print_safe_str");
                 printArgs.push_back(ctx.ir_gen->wrap(safeStr));
             } else {
                 formatStr += "%d";
                 printArgs.push_back(argVal);
             }
         }
         formatStr += "\n";
         
         // Insert format string as first argument
         IRValue* const fmt = ctx.ir_gen->createGlobalStringPtr(formatStr);
         printArgs.insert(printArgs.begin(), fmt);
         
         llvm::Function* printfFunc = ctx.module().getFunction("printf");
         if (printfFunc == nullptr) {
             llvm::FunctionType* const printfType = llvm::FunctionType::get(ctx.builder.getInt32Ty(), {ctx.builder.getInt8Ty()->getPointerTo()}, true);
             printfFunc = llvm::Function::Create(printfType, llvm::Function::ExternalLinkage, "printf", ctx.module());
         }
         return ctx.ir_gen->createCall("printf", printArgs, "print_call");
    } else if (funcName == "free" && ctx.functions.count("free") == 0) {
         // A user-declared `extern "C" free` (FFI, e.g. libc free on a raw ptr) shadows the AIML
         // free keyword — when one exists, fall through to the normal call path (test_ffi). Only the
         // built-in memory `free` (no user decl) runs the §10 ownership check below.
         if (argVals.empty()) { return ctx.ir_gen->getInt32(0); }
         // spec/61 §10 (memV3): `free` is only for a ptr<T> new-box (and the raw dyn_array /
         // iterator handles). A shared<T> is released by refcount, a ref<T> never owns, and a
         // stack value is auto-released at scope — freeing any of those is a compile error. Now
         // reachable because the `free:` statement materializes as a node under memV3.
         if (ctx.memV3) {
             if (auto* const fv = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); fv != nullptr) {
                 Symbol* const fs = (fv->name.find('.') == std::string::npos) ? resolveVariable(fv->name) : nullptr;
                 if (fs != nullptr) {
                     const std::string& tn = fs->typeName;
                     if (tn.rfind("shared<", 0) == 0)
                         LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "free of a shared<T> ('" + fv->name +
                             "'): a shared value is released by refcount at rc 0, never freed (§10/§6.2). "
                             "Let it drop at scope exit.");
                     else if (tn.rfind("ref<", 0) == 0)
                         LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "free of a ref<T> ('" + fv->name +
                             "'): a borrow never owns and must not be freed (§10).");
                     else if (tn.rfind("ptr<", 0) != 0 && tn.rfind("dyn_array<", 0) != 0
                              && tn.rfind("iterator<", 0) != 0)
                         LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "free of a non-heap value '" + fv->name +
                             "' of type '" + tn + "': only a ptr<T> new-box is released with free (§10). "
                             "Stack values are released automatically at scope exit.");
                     else { /* no other case */ }
                 }
             }
         }
         // iterator<T> handles are allocated with C++ `new` (aiml_iter_create_kv)
         // → must be released via aiml_iter_free (delete), not libc free.  Mixing
         // new/free is UB (see spec/54 §5).  Detect the arg's declared type.
         if (auto* const itVarE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); itVarE != nullptr) {
             Symbol* const itSym = resolveVariable(itVarE->name);
             if (itSym != nullptr && itSym->typeName.rfind("iterator<", 0) == 0) {
                 llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                 llvm::Function* const itFree = ctx.getFunction("aiml_iter_free", ctx.builder.getVoidTy(), {i8p});
                 llvm::Value* itPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                 if (itPtr->getType() != i8p) { itPtr = ctx.builder.CreateBitCast(itPtr, i8p); }
                 static_cast<void>(ctx.builder.CreateCall(itFree, {itPtr}));
                 // spec/61 class 4: early release → null the slot so the owner drop is a no-op.
                 llvm::Value* const itSlot = (itSym->ir_alloca_inst != nullptr)
                     ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(itSym->ir_alloca_inst)) : itSym->alloca_inst;
                 if (itSlot != nullptr && itVarE->name.find('.') == std::string::npos) {
                     static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), itSlot));
                 }
                 return ctx.ir_gen->getInt32(0);
             }
         }
         // spec/71 §6: a dyn_array's allocation starts at its length header → aiml_darr_free;
         // the slot is nulled so the owner drop is a no-op.
         if (auto* const dvE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); dvE != nullptr) {
             Symbol* const dvSym = dvE->name.find('.') == std::string::npos ? resolveVariable(dvE->name) : nullptr;
             if (dvSym != nullptr && dvSym->typeName.rfind("dyn_array<", 0) == 0) {
                 llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                 llvm::Value* dp = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                 if (dp->getType() != i8p) { dp = ctx.builder.CreateBitCast(dp, i8p); }
                 static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_darr_free", ctx.builder.getVoidTy(), {i8p}), {dp}));
                 llvm::Value* const dSlot = (dvSym->ir_alloca_inst != nullptr)
                     ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(dvSym->ir_alloca_inst)) : dvSym->alloca_inst;
                 if (dSlot != nullptr) { static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), dSlot)); }
                 return ctx.ir_gen->getInt32(0);
             }
         }
         llvm::Function* freeFunc = ctx.module().getFunction("free");
         if (freeFunc == nullptr) { freeFunc = llvm::Function::Create(llvm::FunctionType::get(ctx.builder.getVoidTy(), {ctx.builder.getInt8Ty()->getPointerTo()}, false), llvm::Function::ExternalLinkage, "free", ctx.module()); }
         llvm::Value* ptrVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
         if (ptrVal->getType() != ctx.builder.getInt8Ty()->getPointerTo()) {
             ptrVal = ctx.builder.CreateBitCast(ptrVal, ctx.builder.getInt8Ty()->getPointerTo());
         }
         // spec/61 §6.1 (memV3): `free` on a ptr<T> box must run the class-based release — deep-free
         // the pointee's owned fields (strings decref, list/map/buffer handles release, owning ptr
         // children followed, nested value models recursed) BEFORE freeing the block. Mirrors the
         // kind-4 scope-drop (emitScopeDrop). Without this, `free:` freed only the shell and every
         // heap field leaked (probe 09). OFF is unaffected (the `free:` node only exists under memV3).
         if (ctx.memV3) {
             // Resolve the freed target's declared type — a plain local OR a member (`<.inst`,
             // `this.field`, `obj.field`). The classgroup __dtor frees its instances via `free: <.inst`,
             // so member targets must deep-free too (the pre-classgroup code only handled plain locals).
             std::string ptrType;
             if (auto* const fv = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); fv != nullptr) {
                 const std::string& nm = fv->name;
                 const size_t dp = nm.find('.');
                 if (dp == std::string::npos) {
                     if (Symbol* const fs = resolveVariable(nm); fs != nullptr) { ptrType = fs->typeName; }
                 } else {
                     std::string base = nm.substr(0, dp);
                     std::string field = nm.substr(dp + 1);
                     std::string cls;
                     if (base == "this" || base == "<") { cls = ctx.currentClassKey(); }
                     else if (Symbol* const bs = resolveVariable(base); bs != nullptr) {
                         cls = bs->typeName;
                         if (cls.rfind("ptr<", 0) == 0 || cls.rfind("ref<", 0) == 0 || cls.rfind("shared<", 0) == 0) {
                             const size_t lt = cls.find('<');
                             if (lt != std::string::npos && cls.back() == '>') { cls = cls.substr(lt + 1, cls.size() - lt - 2); }
                         }
                     } else {
                         // No other case.
                     }
                     auto ci = ctx.classes.find(cls);
                     if (ci != ctx.classes.end() && field.find('.') == std::string::npos) {
                         auto mit = ci->second.members.find(field);
                         if (mit != ci->second.members.end()) { ptrType = mit->second.typeName; }
                     }
                 }
             }
             if (ptrType.rfind("ptr<", 0) == 0 && ptrType.back() == '>') {
                 std::string boxed = ptrType.substr(4, ptrType.size() - 5);
                 auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                 if (ctx.classGroupContainers.count(boxed) != 0) {
                     // spec/58: a classgroup owns heap instances but has no ser descriptor — run its
                     // synthesized __dtor to release them (recurses into subgroups) before the shell free.
                     llvm::Function* const dtor = ctx.module().getFunction(boxed + "___dtor");
                     if (dtor != nullptr) { static_cast<void>(ctx.builder.CreateCall(dtor, { ptrVal })); }
                 } else {
                     auto bi = ctx.classes.find(boxed);
                     if (bi != ctx.classes.end() && bi->second.hasHeapFields && bi->second.serNodesVar != nullptr
                         && bi->second.type != nullptr && ctx.cascadeClasses.count(boxed) == 0) {
                         llvm::Function* const dfree = ctx.getFunction("aiml_ser_free_decoded",
                             ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
                         static_cast<void>(ctx.builder.CreateCall(dfree, { ptrVal,
                             static_cast<llvm::Value*>(bi->second.serNodesVar),
                             ctx.builder.getInt32(bi->second.serNodesCount) }));
                     }
                 }
             }
         }
         static_cast<void>(ctx.builder.CreateCall(freeFunc, {ptrVal}));
         // spec/61 §6.1 (memV3): `free` is an EARLY release — null the slot so the scope-default
         // drop (kind 4/7, null-safe) becomes a no-op instead of double-freeing. Only when the
         // operand is a plain local we can address. (Under memV3 the `free:` node only exists at
         // all — OFF leaves the statement dropped, byte-identical.)
         if (ctx.memV3) {
             if (auto* const fv = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); fv != nullptr) {
                 if (fv->name.find('.') == std::string::npos) {
                     Symbol* const fs = resolveVariable(fv->name);
                     if (fs != nullptr) {
                         llvm::Value* const slot = (fs->ir_alloca_inst != nullptr)
                             ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(fs->ir_alloca_inst))
                             : fs->alloca_inst;
                         auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                         if (slot != nullptr) { static_cast<void>(ctx.builder.CreateStore(
                             llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), slot)); }
                     }
                 }
             }
         }
         return ctx.ir_gen->getInt32(0);
    } else {
        // No other case.
    }
    
    // Normal Call — prefer indirect call via fptable_current for hot-reload support
    IRValue* callRes = nullptr;
    CompilerContext::FunctionInfo* funcInfo = resolveFunction(funcName);
    // spec/29_2 §16: note the called function on the body being compiled right now,
    // so that sys.bundle takes it along.  Same mechanism as referencedTypes:
    // bundleTrackingTarget points to the function that is being created.
    if (funcInfo != nullptr && !ctx.bundleTrackingTarget.empty() &&
        ctx.bundleTrackingTarget != funcName &&
        ctx.functions.count(ctx.bundleTrackingTarget) != 0) {
        ctx.functions[ctx.bundleTrackingTarget].referencedFuncs.insert(funcName);
    }
    // spec/66 §5.6: a call of `<Service>_<endpoint>` or `<Service>__describe`
    // counts as a use of the service.
    if (!ctx.inServiceSynthFn) {
        for (const auto& sd : ctx.serviceDecls) {
            if (funcName.rfind(sd.first + "_", 0) == 0) { ctx.serviceUses.insert(sd.first); }
        }
    }
    llvm::Function* f = funcInfo != nullptr ? funcInfo->func : ctx.module().getFunction(funcName);

    // meta: [deprecated] → warn at this call site (one per usage location).
    // Emit the full call YAML node so callers can grep/parse+replace the output.
    if (funcInfo != nullptr && funcInfo->deprecated) {
        LOG_WARNING(ctx.fmtLoc(call->sourceNode) + "'" + funcName +
                    "' is deprecated — " + exprToAiml(call));
    }

    // spec/61 §3.1 caller-move: an argument passed to a `consumed` parameter is MOVED into
    // the callee — the caller must no longer free it.  Remove its pending scope-drop (safe:
    // consumeLocalDrop only drops a matching plain-local's drop, so at worst a leak, never a
    // double-free).  All consumed params are pointer/handle types (validated at the def), so
    // the callee receives the same handle — a true move, not a copy.
    // spec/61 §8: an owning container call result passed to a non-consumed param is released after the call.
    if (funcInfo != nullptr && ctx.lifetimeDropsEnabled) {   // spec/61 class 4: an iterator argument moves into the callee
        for (auto& a : call->args) { moveIteratorArg(a.get()); }
    }
    if (funcInfo != nullptr && ctx.memV3 && ctx.lifetimeDropsEnabled) {   // spec/61 §8: ptr<T> parameters take the box
        for (size_t i = 0; i < call->args.size() && i < funcInfo->argTypeNames.size(); ++i) {
            movePtrArg(call->args[i].get(), funcInfo->argTypeNames[i], funcName,
                       i < funcInfo->argNames.size() ? funcInfo->argNames[i] : "");
        }
    }
    if (funcInfo != nullptr && ctx.lifetimeDropsEnabled && !funcInfo->argLifetimes.empty()) {
        for (size_t i = 0; i < call->args.size() && i < funcInfo->argLifetimes.size(); ++i) {
            if (funcInfo->argLifetimes[i] != "consumed") { continue; }
            if (i < funcInfo->argTypeNames.size() && (isCoownedArgument(funcInfo->argTypeNames[i]) || funcInfo->argTypeNames[i].rfind("ptr<", 0) == 0)) { continue; }
            consumeLocalDrop(call->args[i].get());                 // moved-out local: no scope-drop
            // A directly-passed interpolation temp ("x-${i}") is also moved into the callee —
            // remove it from the statement-temp decref list, else the caller frees it at stmt end
            // AND the callee frees it → double-free/UAF (spec/61 §3.1). consumeLocalDrop misses it
            // (not a VariableExpr); consumeStringTemp matches the evaluated temp value.
            if (i < argVals.size()) {
                consumeStringTemp(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[i])));
            }
        }
    }

    // Keep original values for ownership lookup; ABI coercion can replace an
    // aggregate value with its address.
    const auto evaluatedArgs = argVals;
    if (callSignature.valid) { transferCallArgumentTemps(callSignature, evaluatedArgs); }

    // Coerce argument types (pointer/struct adjustments) — shared for both paths
    auto coerceArgs = [&]() {
        if (f == nullptr) { return; }
        for (size_t i = 0; i < argVals.size(); ++i) {
            if (i >= f->arg_size()) { continue; }
            llvm::Type* expectedTy = f->getFunctionType()->getParamType(i);
            llvm::Value* actualVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[i]));
            if (actualVal == nullptr) {
                LOG_ERROR(ctx.fmtLoc() + "Null LLVM value passed as argument " + std::to_string(i) +
                          " for function " + funcName);
                continue;
            }
            llvm::Type* actualTy = actualVal->getType();

            if (expectedTy->isPointerTy() && actualTy->isStructTy()) {
                // Take the address of the caller's lvalue — plain variable OR
                // dotted member-access (out.inner).  emitLValueAddress handles
                // by-ref sources (load stored ptr) and nested field GEPs.
                std::string lvTy;
                if (IRValue* addr = emitLValueAddress(call->args[i].get(), lvTy); addr != nullptr) {
                    actualVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(addr));
                    argVals[i] = ctx.ir_gen->wrap(actualVal);
                    actualTy   = actualVal->getType();
                }
            }
            // spec/58 §5.2 + spec/61 §8: an interface-typed parameter
            // (ptr<Iface> as well as ref<Iface>) is a FAT POINTER {obj, vtable}.  A
            // concrete class pointer must be upcast here.  When that was
            // missing, the object arrived as a bare pointer, the callee read the
            // vtable from the wrong place and the first interface call
            // dereferenced null — crash in jitRun (addr=nil), or with
            // ref<Iface> an IR verifier error.  Only BUILT-IN interfaces
            // (mirror.RpcHandler) worked, because they take a different path;
            // every self-declared `- interface:` crashed.
            if (auto* fatTy = llvm::dyn_cast<llvm::StructType>(expectedTy); fatTy != nullptr) {
                if (actualTy->isPointerTy() && fatTy->hasName() &&
                    fatTy->getName().starts_with("AimlFatPtr_")) {
                    const std::string srcTy = declaredTypeOfExpr(call->args[i].get());
                    llvm::Value* fat = srcTy.empty()
                        ? nullptr : buildInterfaceUpcast(actualVal, srcTy, fatTy);
                    if (fat != nullptr) { argVals[i] = ctx.ir_gen->wrap(fat); continue; }
                    const std::string iface = fatTy->getName().str().substr(11);
                    LOG_ERROR(ctx.fmtLoc() + "'" + funcName + "': argument " +
                              std::to_string(i + 1) + " cannot be passed as " + iface +
                              (srcTy.empty()
                                 ? " — the argument's type is not resolvable here; pass a typed local"
                                 : " — '" + srcTy + "' does not declare `implements: [" + iface + "]`"));
                    continue;
                }
            }
            if (expectedTy->isPointerTy() && actualTy->isPointerTy() && expectedTy != actualTy) {
                argVals[i] = ctx.ir_gen->wrap(ctx.builder.CreateBitCast(actualVal, expectedTy));
            }
            // list<T>/map<T> field access returns ptr to struct; load by value when callee expects struct
            if (expectedTy->isStructTy() && actualTy->isPointerTy()) {
                argVals[i] = ctx.ir_gen->wrap(ctx.builder.CreateLoad(expectedTy, actualVal, "struct_arg_load"));
            }
            argVals[i] = ctx.ir_gen->wrap(convertNumericArg(
                static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[i])), expectedTy,
                i < call->args.size() ? call->args[i].get() : nullptr, funcName, i));

            // Hard type-mismatch guard: after all coercions, a numeric parameter
            // (i32/enum/bool/float) that receives a pointer value (e.g. a string
            // literal) can NEVER be valid.  Catch it HERE with a source location
            // instead of letting the LLVM IR verifier fail later with the
            // unhelpful "'__aiml_user_main' verification FAILED".  Mirrors the
            // enum-assignment check in visitSetStmt.
            llvm::Type* finalTy =
                static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[i]))->getType();
            if ((expectedTy->isIntegerTy() || expectedTy->isFloatingPointTy()) &&
                finalTy->isPointerTy()) {
                std::string pname = (funcInfo != nullptr && i < funcInfo->argNames.size())
                                        ? funcInfo->argNames[i]
                                        : ("arg" + std::to_string(i));
                std::string hint =
                    expectedTy->isIntegerTy()
                        ? " — passing a string/pointer where an integer- or "
                          "enum-typed argument is expected; use EnumType.<value> "
                          "or an int literal"
                        : " — passing a string/pointer where a float-typed "
                          "argument is expected";
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Call to '" + funcName +
                          "': argument " + std::to_string(i + 1) + " ('" + pname +
                          "') type mismatch" + hint);
            }
        }
    };

    if (f != nullptr && funcInfo != nullptr && funcInfo->fptable_index >= 0) {
        // ── Indirect call via __aiml_fptable_current[idx] ────────────────────
        llvm::GlobalVariable* const cur_gv =
            ctx.module().getNamedGlobal("__aiml_fptable_current");
        if (cur_gv != nullptr) {
            coerceArgs();
            if (!f->isVarArg() && argVals.size() < f->arg_size())
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Not enough arguments for function " + funcName);

            auto* const i8p  = llvm::PointerType::get(ctx.context, 0);  // opaque ptr (LLVM 18+)
            auto* const i32  = llvm::Type::getInt32Ty(ctx.context);
            llvm::Value* const slot = ctx.builder.CreateGEP(
                cur_gv->getValueType(), cur_gv,
                {llvm::ConstantInt::get(i32, 0),
                 llvm::ConstantInt::get(i32, funcInfo->fptable_index)},
                "fptable_slot");
            llvm::Value* const fp_raw = ctx.builder.CreateLoad(i8p, slot, "fp_raw");
            llvm::Value* const fp = ctx.builder.CreateBitCast(
                fp_raw, f->getType(), "fp");

            std::vector<llvm::Value*> rawArgs;
            for (auto& av : argVals) {
                rawArgs.push_back(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(av)));
            }

            if (llvm::BasicBlock* const ud = unwindDest(true); ud != nullptr) {
                llvm::Function* const cur = ctx.builder.GetInsertBlock()->getParent();
                llvm::BasicBlock* const cont =
                    llvm::BasicBlock::Create(ctx.context, "invoke_cont", cur);
                llvm::Value* const invRes = ctx.builder.CreateInvoke(
                    f->getFunctionType(), fp, cont, ud, rawArgs,
                    f->getReturnType()->isVoidTy() ? "" : funcName + "_inv");
                callRes = ctx.ir_gen->wrap(invRes);
                ctx.builder.SetInsertPoint(cont);
            } else {
                llvm::Value* const res = ctx.builder.CreateCall(
                    f->getFunctionType(), fp, rawArgs, f->getReturnType()->isVoidTy() ? "" : funcName + "_icall");
                callRes = ctx.ir_gen->wrap(res);
            }
        } else {
            // fptable not yet emitted (e.g. during registerTypes pass) — direct call.
            // MUST still honor an active try/catch: inside a try block every call
            // has to be an `invoke` unwinding to the catch landingpad, otherwise a
            // thrown exception sails past the handler (uncaught → AOT std::terminate
            // / JIT top-level).  This branch previously emitted a plain call and
            // silently broke try/catch around any fptable-eligible user function.
            coerceArgs();
            if (llvm::BasicBlock* const ud = unwindDest(true); ud != nullptr) {
                llvm::Function* const cur = ctx.builder.GetInsertBlock()->getParent();
                llvm::BasicBlock* const cont =
                    llvm::BasicBlock::Create(ctx.context, "invoke_cont", cur);
                std::vector<llvm::Value*> rawArgs;
                for (auto& av : argVals) {
                    rawArgs.push_back(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(av)));
                }
                llvm::Value* const invRes = ctx.builder.CreateInvoke(
                    f, cont, ud, rawArgs, f->getReturnType()->isVoidTy() ? "" : funcName + "_inv");
                callRes = ctx.ir_gen->wrap(invRes);
                ctx.builder.SetInsertPoint(cont);
            } else {
                callRes = ctx.ir_gen->createCall(f->getName().str(), argVals);
            }
        }
    } else if (f != nullptr) {
        // ── Direct call (builtins / external / functions outside fptable) ─────
        if (!f->isVarArg() && argVals.size() < f->arg_size())
            LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Not enough arguments for function " + funcName +
                      ". Expected " + std::to_string(f->arg_size()) +
                      ", got " + std::to_string(argVals.size()));
        coerceArgs();
        if (llvm::BasicBlock* const ud = unwindDest(funcInfo != nullptr); ud != nullptr) {
            llvm::Function* const currentFunc = ctx.builder.GetInsertBlock()->getParent();
            llvm::BasicBlock* const invokeCont =
                llvm::BasicBlock::Create(ctx.context, "invoke_cont", currentFunc);
            std::vector<llvm::Value*> rawArgs;
            for (auto arg : argVals) {
                rawArgs.push_back(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(arg)));
            }
            llvm::Value* const invRes = ctx.builder.CreateInvoke(
                f, invokeCont, ud, rawArgs, f->getReturnType()->isVoidTy() ? "" : funcName + "_inv");
            callRes = ctx.ir_gen->wrap(invRes);
            ctx.builder.SetInsertPoint(invokeCont);
        } else {
            callRes = ctx.ir_gen->createCall(f->getName().str(), argVals);
        }
    } else {
        // No other case.
    }

    // ── fn<...> variable — indirect call through stored function pointer ──────
    if (callRes == nullptr) {
        Symbol* const fnSym = resolveVariable(funcName);
        if (fnSym != nullptr && fnSym->typeName.rfind("fn<", 0) == 0 && fnSym->typeName.back() == '>') {
            auto* const i8p = llvm::PointerType::get(ctx.context, 0);

            // Load the i8* function pointer from its alloca
            llvm::Value* const fnAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
                fnSym->ir_alloca_inst != nullptr ? fnSym->ir_alloca_inst
                                      : ctx.ir_gen->wrap(fnSym->alloca_inst)));
            llvm::Value* const fnPtr = ctx.builder.CreateLoad(i8p, fnAlloca, funcName + "_fp");

            // Build LLVM FunctionType from the fn<params:ret> annotation
            FnTypeInfo fi = parseFnType(fnSym->typeName);
            // same parameter ABI as the concrete target (visitFunction): containers and rc models
            // travel as handle pointers (spec/61 §8)
            std::vector<llvm::Type*> paramTys;
            std::deque<bool> handleParam;
            for (auto& pt : fi.paramTypes) {
                const bool h = CompilerContext::isByrefParamType(pt) || ctx.isRefcountModel(pt);
                llvm::Type* const t = h ? i8p : ctx.getLLVMType(pt);
                paramTys.push_back(t != nullptr ? t : i8p);
                handleParam.push_back(h);
            }
            llvm::Type* const retTy = (fi.retType.empty() || fi.retType == "void")
                ? llvm::Type::getVoidTy(ctx.context)
                : (ctx.isRefcountModel(fi.retType) || ctx.isMemV3ContainerHandle(fi.retType)) ? i8p
                : (ctx.getLLVMType(fi.retType) != nullptr ? ctx.getLLVMType(fi.retType) : i8p);

            llvm::FunctionType* const fnTy = llvm::FunctionType::get(retTy, paramTys, false);

            // spec/61 §8: a ptr<T> parameter of the target takes the box (same rule as direct calls)
            if (ctx.memV3 && ctx.lifetimeDropsEnabled) {
                for (size_t ai = 0; ai < call->args.size() && ai < fi.paramTypes.size(); ++ai) {
                    movePtrArg(call->args[ai].get(), fi.paramTypes[ai], funcName, "#" + std::to_string(ai + 1));
                }
            }
            std::vector<llvm::Value*> rawArgs;
            for (size_t ai = 0; ai < argVals.size(); ++ai) {
                llvm::Value* raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[ai]));
                // a handle / ref<T> / ptr<T> parameter takes the address of a value argument (as coerceArgs)
                const bool wantPtr = ai < paramTys.size() && paramTys[ai]->isPointerTy();
                if (ai < handleParam.size() && (handleParam[ai] || wantPtr) && raw != nullptr && raw->getType()->isStructTy()
                    && ai < call->args.size()) {
                    std::string lvTy;
                    if (IRValue* const addr = emitLValueAddress(call->args[ai].get(), lvTy); addr != nullptr) {
                        raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(addr));
                    }
                }
                rawArgs.push_back(raw);
            }

            llvm::Value* const res = callOrInvoke(ctx, fnTy, fnPtr, rawArgs, retTy->isVoidTy() ? "" : funcName + "_icall");
            finishCallArguments(call, evaluatedArgs);
            if (fi.retType == "string") { aimlTrackStringTemp(ctx, res); }
            return retTy->isVoidTy() ? nullptr : ctx.ir_gen->wrap(res);
        }
    }

    if (callRes == nullptr) {
        // spec/65 F65-4/F65-5/F65-12: in a restricted session the host's export
        // table decides, not the absence of a declaration.
        // A denied symbol is reported as DENIED and not as
        // "unknown" — a misleading diagnostic is worse than a
        // refusal, and nothing needs hiding here (F65-16: levels are not secret).
        if (aiml::clearance::restricted()) {
            const int32_t lvl = aiml::clearance::exportedLevel(funcName);
            const int32_t own = aiml::clearance::sessionClearance();
            if (lvl == aiml::clearance::kAbsent) {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                          "clearance-denied: `" + funcName + "` is not reachable — the "
                          "host does not offer it (omission never grants, spec/65 F65-5). "
                          "Either a typo, or it does not belong to the offered "
                          "surface.");
            } else if (own > lvl) {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                          "clearance-denied: `" + funcName + "` is at level " +
                          std::to_string(lvl) + ", this session has clearance " +
                          std::to_string(own) + " (spec/65 F65-4: only what satisfies "
                          "`clearance <= level` is reachable).");
            } else {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                          "clearance: `" + funcName + "` is cleared (level " +
                          std::to_string(lvl) + "), but the host has registered no SIGNATURE for it "
                          "— without it the call cannot be compiled "
                          "(spec/65 F65-24: signature and address are the second half "
                          "of the handover).");
            }
            return nullptr;
        }
        LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Unknown function: " + funcName);
        return nullptr;
    }
    if (callSignature.valid) { finishCallArguments(call, evaluatedArgs); }
    // spec/61 §3.2 Part 2: a `producer` free function returning a fresh STRING, used as a TRANSIENT
    // sub-expression (e.g. `set_text(…, build_card_text(card))`), must be decref'd at statement end.
    // Register it as an owned stmt-temp; a consuming decl/set/push/return removes it via
    // consumeStringTemp (its own scope-drop then handles it) — so bound uses don't double-free.
    if (callRes != nullptr && ctx.lifetimeDropsEnabled && !ctx.stmtTempStack.empty()) {
        const size_t dp = funcName.rfind('.');
        std::string shortName = (dp == std::string::npos) ? funcName : funcName.substr(dp + 1);
        if ((callSignature.valid && callSignature.returnType == "string" && callSignature.ownsReturn)
            || (!callSignature.valid && ctx.stringProducerFns.count(shortName) > 0)) {
            aimlTrackStringTemp(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(callRes)));
        }
    }
    return callRes;
}
IRValue* Compiler::visitObjectMethodCall(const std::string& baseName, const std::string& methodName, Symbol* sym, CallExpr* call) {
    // spec/58 §12.2: on a group-interface value only the exports exist —
    // `call: [x.export]` yields the export; anything else is GI-11.
    {
        std::string gq = groupInterfaceOf(sym->typeName);
        if (!gq.empty() && methodName.rfind("__gi_", 0) != 0 && methodName.find('.') == std::string::npos) {
            std::string ifaceType;
            return emitGroupExport(sym, gq, methodName, call, ifaceType);
        }
    }
    // ── dyn_array<T>.free ─────────────────────────────────────────────────────
    if (sym->typeName.rfind("dyn_array<", 0) == 0 && sym->typeName.back() == '>' && methodName == "free") {
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Value* const ptrAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
            sym->ir_alloca_inst != nullptr ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst)));
        llvm::Value* const rawPtr = ctx.builder.CreateLoad(i8p, ptrAlloca, "darr_free_ptr");
        // spec/71 §6: the allocation starts at the length header in front of the elements.
        static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_darr_free", ctx.builder.getVoidTy(), {i8p}), {rawPtr}));
        // spec/61 §5.6 (memV3): `.free` is an EARLY release — null the slot so the Class-4
        // scope-default drop (kind 9) becomes a null no-op (free(NULL)), preventing a double free.
        if (ctx.memV3) {
            static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), ptrAlloca));
        }
        return ctx.ir_gen->getInt32(0);
    }

    std::string className = sym->typeName;
    if ((className.rfind("ptr<", 0) == 0 || className.rfind("ref<", 0) == 0) && className.back() == '>') {
         className = className.substr(4, className.length() - 5);
    } else if (className.rfind("shared<", 0) == 0 && className.back() == '>') {
         // spec/61 §6.2: a shared<Class> handle points at the fields like ptr<Class>
         // (the rc sits in front of them), so methods dispatch the same way.
         className = className.substr(7, className.length() - 8);
    } else {
        // No other case.
    }

    // spec/71 §8: a retired collection name is a compile error that names its replacement.
    {
        std::string repl = aiml::vocab::retiredMethod(className, methodName);
        if (!repl.empty()) {
            LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                      aiml::vocab::retiredMessage(baseName + "." + methodName, repl));
            return ctx.ir_gen->getInt32(0);
        }
    }

    // meta: [deprecated] on a class/interface method → warn at this call site.
    {
        auto dep = ctx.functions.find(className + "_" + methodName);
        if (dep != ctx.functions.end() && dep->second.deprecated) {
            LOG_WARNING(ctx.fmtLoc(call->sourceNode) +
                        "'" + className + "." + methodName + "' is deprecated — " +
                        exprToAiml(call));
        }
    }

    IRValue* baseAlloca = sym->ir_alloca_inst != nullptr ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst);
    IRType* baseElemTy = sym->ir_element_type != nullptr ? sym->ir_element_type : ctx.ir_gen->wrapType(sym->element_type);

    // list/map by-ref args: the alloca contains a pointer to the real struct,
    // not the struct itself.  Method dispatch expects baseAlloca = ptr-to-struct,
    // so deref once.  Spec/22_call_semantics.md.
    if (sym->is_byref_arg) {
        auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Value* const allocaRaw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
        llvm::Value* const loaded = ctx.builder.CreateLoad(i8p, allocaRaw, "byref_deref");
        baseAlloca = ctx.ir_gen->wrap(loaded);
    }

    // ── spec/78: union receiver — the numeric tag queries `type_of` and `is`. ──
    // The slot holds an opaque pointer to the heap box { i32 tag, i8* payload };
    // load it, then read field 0 (the tag).  All comparison is numeric (F78-3).
    if (ctx.isUnionType(className)) {
        const CompilerContext::UnionInfo* const ui = ctx.unionInfoFor(className);
        auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::StructType* const boxTy = ctx.getUnionBoxType();
        llvm::Value* const allocaRaw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
        llvm::Value* const box = ctx.builder.CreateLoad(i8p, allocaRaw, "union_box");
        if (methodName == "type_of") {
            llvm::Value* const tagPtr = ctx.builder.CreateStructGEP(boxTy, box, 0, "union_tag_ptr");
            llvm::Value* const tag = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), tagPtr, "union_tag");
            return ctx.ir_gen->wrap(tag);
        }
        if (methodName == "is") {
            std::string tn;
            if (!call->args.empty()) {
                if (auto* const v = dynamic_cast<VariableExpr*>(call->args[0].get()); v != nullptr) { tn = v->name; }
            }
            auto bit = (ui != nullptr) ? ui->byType.find(tn) : std::map<std::string,int>::const_iterator();
            if (ui == nullptr || bit == ui->byType.end()) {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "union '" + className + "': `is` names '" +
                          tn + "', which is not one of its member types (spec/78 §4).");
                return ctx.ir_gen->getInt32(0);
            }
            llvm::Value* const tagPtr = ctx.builder.CreateStructGEP(boxTy, box, 0, "union_tag_ptr");
            llvm::Value* const tag = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), tagPtr, "union_tag");
            llvm::Value* const cmp = ctx.builder.CreateICmpEQ(tag, ctx.builder.getInt32(bit->second), "union_is");
            return ctx.ir_gen->wrap(ctx.builder.CreateZExt(cmp, ctx.builder.getInt32Ty(), "union_is_i32"));
        }
        LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "union '" + className + "' has no method '" + methodName +
                  "' — a union exposes `type_of` and `is`; narrow with a guarded `cast` or a cascade "
                  "function for its data (spec/78 §4).");
        return ctx.ir_gen->getInt32(0);
    }

    // Interface virtual dispatch: if sym is ptr<Iface>, lookup method slot,
    // load vtbl from fat pointer, indirect call with obj as `this`.
    {
        auto ifaceIt = ctx.interfaces.find(className);
        // spec/61 §5.4: a ref<Iface> BORROW dispatches through the SAME fat-pointer {obj,vtable} as an
        // owning ptr<Iface> — only ownership differs, not the call. Accept both so a borrowed handler
        // read from a container/store (e.g. `handlers.get(m)` → ref<RpcHandler>) can be invoked.
        if (ifaceIt != ctx.interfaces.end()
            && (sym->typeName.rfind("ptr<", 0) == 0 || sym->typeName.rfind("ref<", 0) == 0)) {
            const auto& iface = ifaceIt->second;
            int32_t slot = -1;
            for (size_t i = 0; i < iface.methods.size(); ++i) {
                if (iface.methods[i].name == methodName) { slot = static_cast<int>(i); break; }
            }
            if (slot < 0) {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                    "interface '" + className + "' has no method '" + methodName + "'");
                return ctx.ir_gen->getInt32(0);
            }
            const auto& m = iface.methods[slot];
            auto* i8p = ctx.builder.getInt8Ty()->getPointerTo();
            auto* const fpTy = iface.fatPtrType;
            if (fpTy == nullptr) {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                    "interface '" + className + "' fat-pointer type not materialised");
                return ctx.ir_gen->getInt32(0);
            }
            llvm::Value* const fpPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
            llvm::Value* const objField  = ctx.builder.CreateStructGEP(fpTy, fpPtr, 0, "fp_obj_p");
            llvm::Value* const vtblField = ctx.builder.CreateStructGEP(fpTy, fpPtr, 1, "fp_vtbl_p");
            llvm::Value* const objPtr  = ctx.builder.CreateLoad(i8p, objField,  "fp_obj");
            llvm::Value* const vtblPtr = ctx.builder.CreateLoad(i8p, vtblField, "fp_vtbl");

            // Build function type from interface signature — MUST mirror visitFunction's lowering
            // (and the interface conformance check) so the indirect signature matches the real vtable
            // function: a memV3 container / refcount-model RETURN is a handle pointer (i8p), not the
            // inline struct. Otherwise a list<string> return took the >8-byte struct/sret path here
            // while the callee returned i8p → garbage data pointer (test_iface_list_return*).
            llvm::Type* retTy = nullptr;
            if (m.returnType.empty() || m.returnType == "void") {
                retTy = llvm::Type::getVoidTy(ctx.context);
            }
            else if (ctx.isRefcountModel(m.returnType) || ctx.isMemV3ContainerHandle(m.returnType)) {
                retTy = i8p;
            }
            else {
                IRType* const irt = ctx.ir_gen->resolveType(m.returnType);
                retTy = irt != nullptr ? static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(irt)) : i8p;
            }
            std::vector<llvm::Type*> paramTys;
            paramTys.push_back(i8p); // this
            for (const auto& a : m.args) {
                const std::string& at = a.second;
                const bool byref = CompilerContext::isByrefParamType(at);
                if (byref || ctx.isRefcountModel(at)) { paramTys.push_back(i8p); continue; }
                IRType* const irt = ctx.ir_gen->resolveType(at);
                paramTys.push_back(irt != nullptr ? static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(irt)) : i8p);
            }
            auto* const fnTy = llvm::FunctionType::get(retTy, paramTys, false);

            // Load slot from vtbl.  Vtbl layout: [i8* method0, i8* method1, ...].
            // GEP slot then load function pointer.
            auto* const slotsTy = llvm::ArrayType::get(i8p, iface.methods.size());
            llvm::Value* const slotsBase = ctx.builder.CreateBitCast(vtblPtr,
                slotsTy->getPointerTo(), "vtbl_slots");
            llvm::Value* const slotPtr = ctx.builder.CreateInBoundsGEP(slotsTy, slotsBase,
                {ctx.builder.getInt32(0), ctx.builder.getInt32(slot)}, "vtbl_slot");
            llvm::Value* const fnPtr = ctx.builder.CreateLoad(i8p, slotPtr, "vtbl_fn");

            // Eagerly eval call args.
            std::vector<llvm::Value*> callArgs;
            std::vector<IRValue*> evaluatedArgs;
            callArgs.push_back(objPtr);
            for (size_t ai = 0; ai < call->args.size(); ++ai) {
                IRValue* const av = visitExpression(call->args[ai].get());
                if (av == nullptr) { return nullptr; }
                llvm::Value* raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(av));
                evaluatedArgs.push_back(av);
                trackCallArgument(call->args[ai].get(), av);
                // "expected ptr, got struct" coercion for the vtable-dispatch
                // path — mirrors coerceArgs()/the direct-method path.  A struct
                // lvalue (plain variable OR member-access) passed where the
                // interface method declares ptr<T> must be passed by ADDRESS,
                // not loaded by value.  paramTys[0] = implicit this.
                const size_t paramIdx = ai + 1;
                if (raw != nullptr && raw->getType()->isStructTy() &&
                    paramIdx < paramTys.size() && paramTys[paramIdx]->isPointerTy()) {
                    std::string lvTy;
                    if (IRValue* const addr = emitLValueAddress(call->args[ai].get(), lvTy); addr != nullptr) {
                        llvm::Value* pv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(addr));
                        if (pv->getType() != paramTys[paramIdx]) {
                            pv = ctx.builder.CreateBitCast(pv, paramTys[paramIdx]);
                        }
                        raw = pv;
                    }
                }
                callArgs.push_back(raw);
            }

            if (ctx.lifetimeDropsEnabled) {
                for (size_t ai = 0; ai < call->args.size() && ai < m.args.size(); ++ai) {
                    moveIteratorArg(call->args[ai].get());
                    if (ctx.memV3) { movePtrArg(call->args[ai].get(), m.args[ai].second, m.name, m.args[ai].first); }
                    if (ai < m.argLifetimes.size() && m.argLifetimes[ai] == "consumed"
                        && !isCoownedArgument(m.args[ai].second)
                        && m.args[ai].second.rfind("ptr<", 0) != 0) {
                        consumeLocalDrop(call->args[ai].get());
                    }
                }
            }

            transferCallArgumentTemps(resolveCallSignature(call->functionName), evaluatedArgs);

            // Struct return: vtable points to a sret-stub (see getOrCreateSretStub
            // in ast_compiler.cpp).  Match the stub's signature here — allocate
            // a temp at function entry, pass as sret out-param, load the result.
            // Direct (non-vtable) calls go straight to the real fn; LLVM auto-
            // ABI keeps caller + callee in sync for that path.
            if (retTy->isStructTy()) {
                std::vector<llvm::Type*> sretParamTys;
                sretParamTys.push_back(i8p);                       // sret slot
                for (auto* t : paramTys) { sretParamTys.push_back(t); }
                auto* const sretFnTy = llvm::FunctionType::get(
                    llvm::Type::getVoidTy(ctx.context), sretParamTys, false);

                llvm::Function* curF = ctx.builder.GetInsertBlock()->getParent();
                auto savedIP = ctx.builder.saveIP();
                ctx.builder.SetInsertPoint(&curF->getEntryBlock(),
                                           curF->getEntryBlock().getFirstInsertionPt());
                llvm::Value* const sretSlot = ctx.builder.CreateAlloca(retTy, nullptr, "iface_sret");
                ctx.builder.restoreIP(savedIP);

                std::vector<llvm::Value*> sretCallArgs;
                sretCallArgs.push_back(sretSlot);
                for (auto* v : callArgs) { sretCallArgs.push_back(v); }

                llvm::CallBase* ci = callOrInvoke(ctx, sretFnTy, fnPtr, sretCallArgs, "");
                ci->addParamAttr(0, llvm::Attribute::getWithStructRetType(ctx.context, retTy));

                llvm::Value* const loaded = ctx.builder.CreateLoad(retTy, sretSlot, "iface_call");
                finishCallArguments(call, evaluatedArgs);
                return ctx.ir_gen->wrap(loaded);
            }

            // LLVM forbids a name suffix on void calls, so only name non-void ones.
            llvm::Value* const res = callOrInvoke(ctx, fnTy, fnPtr, callArgs,
                retTy->isVoidTy() ? "" : "iface_call");
            finishCallArguments(call, evaluatedArgs);
            if (retTy->isVoidTy()) { return nullptr; }
            // spec/61 §4/§8: a string return is owning → owned statement temp (adopted by a binding,
            // released after a transient use), same as the direct method path.
            if (m.returnType == "string" && ctx.lifetimeDropsEnabled && !ctx.stmtTempStack.empty()) {
                aimlTrackStringTemp(ctx, res);
            }
            return ctx.ir_gen->wrap(res);
        }
    }

    // mirror_session.register/register_id/unregister: capture object type for builtin handler
    if (className == "mirror_session" &&
        (methodName == "register" || methodName == "register_id" || methodName == "unregister")) {
        if (!call->args.empty()) {
            if (auto* const varEx = dynamic_cast<VariableExpr*>(call->args[0].get()); varEx != nullptr) {
                Symbol* const objSym = resolveVariable(varEx->name);
                if (objSym != nullptr) { ctx.deserializeTargetType = objSym->typeName; }
            }
        }
    }

    // mirror_event.type_enum() → MirrorEventType (i32).  mirror_event is a
    // real struct (isBuiltin=false) so the builtinMethods path below is not
    // consulted — handle the typed-getter here by GEP'ing the type-string
    // field (0) and mapping it via the runtime.
    if (className == "mirror_event" && methodName == "type_enum") {
        auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Value* rawBase = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
        auto* const baseElemRaw = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(baseElemTy));
        if (baseElemRaw->isPointerTy()) {
            rawBase = ctx.builder.CreateLoad(baseElemRaw, rawBase, "deref_ev");
        }
        auto* const evTy = static_cast<llvm::StructType*>(ctx.getLLVMType("mirror_event"));
        llvm::Value* const typePtr = ctx.builder.CreateStructGEP(evTy, rawBase, 0, "ev_type_ptr");
        llvm::Value* const typeStr = ctx.builder.CreateLoad(i8p, typePtr, "ev_type_str");
        return ctx.ir_gen->wrap(ctx.builder.CreateCall(
            ctx.getFunction("aiml_mirror_type_enum", ctx.builder.getInt32Ty(), {i8p}),
            {typeStr}, "ev_type_enum"));
    }

    // Builtin class dispatch (buffer, process, http handles, ...)
    {
        auto classIt = ctx.classes.find(className);
        if (classIt != ctx.classes.end() && classIt->second.isBuiltin) {
            auto& bm = classIt->second.builtinMethods;

            // If preLoadBase, load the handle ptr from alloca before invoking the handler.
            // HTTP handles use this. Existing builtins (socket, ws, etc.) load internally.
            llvm::Value* const rawAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
            llvm::Value* const baseForHandler = classIt->second.preLoadBase
                ? ctx.builder.CreateLoad(ctx.builder.getInt8Ty()->getPointerTo(), rawAlloca, "h_base")
                : rawAlloca;

            // Direct method match
            auto methodIt = bm.find(methodName);
            if (methodIt != bm.end()) {
                const bool uploadBorrow = className == "gl_buffer" && methodName == "update_range";
                std::vector<IRValue*> uploadArguments;
                auto evalExpr = [this, uploadBorrow, &uploadArguments](AIML::AST::Expr* e) -> IRValue* {
                    IRValue* value = this->visitExpression(e);
                    if (uploadBorrow && value != nullptr) {
                        trackCallArgument(e, value);
                        uploadArguments.push_back(value);
                    }
                    return value;
                };
                const bool updateRange = className == "gl_buffer" && methodName == "update_range" && call->args.size() == 2;
                if (updateRange ? (glOperandType(call->args[1].get()) != "buffer<u8>") : false) {
                    LOG_ERROR(ctx.fmtLoc() + "gl_buffer.update_range: expected buffer<u8>");
                    return nullptr;
                }
                if ((className == "gl_buffer" || className == "gl_vao") && methodName == "free"
                    && (sym->is_param || sym->typeName.rfind("ref<", 0) == 0)) {
                    LOG_ERROR(ctx.fmtLoc() + "spec/61: cannot free a borrowed GL resource");
                    return nullptr;
                }
                IRValue* const res = methodIt->second(ctx, baseForHandler, call, evalExpr);
                if (uploadBorrow) { finishCallArguments(call, uploadArguments); }
                // spec/43_2 §5.5: free() is the early close of an owned gl_texture — null the
                // variable/field so its later owner drop is a no-op.
                if ((className == "gl_texture" || className == "gl_cubemap" || className == "gl_timer_query" || className == "gl_buffer" || className == "gl_vao") && methodName == "free" && classIt->second.preLoadBase
                    && (llvm::isa<llvm::AllocaInst>(rawAlloca) || llvm::isa<llvm::GetElementPtrInst>(rawAlloca)
                        || llvm::isa<llvm::GlobalVariable>(rawAlloca))) {
                    static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(ctx.builder.getPtrTy()), rawAlloca));
                }
                return res;
            }

            // Chained method dispatch: methodName contains a dot (e.g., "headers.put" on resp)
            // The first segment is a zero-arg field accessor, the rest is dispatched on the result.
            const size_t chainDot = methodName.find('.');
            if (chainDot != std::string::npos) {
                std::string fieldName = methodName.substr(0, chainDot);
                std::string subMethod = methodName.substr(chainDot + 1);
                auto fieldIt = bm.find(fieldName);
                if (fieldIt != bm.end()) {
                    auto dummyEval = [](AIML::AST::Expr*) -> IRValue* { return nullptr; };
                    // The chain below works on the raw AimlHttpMap → no memV3 handle copy.
                    const bool prevRawView = ctx.httpMapRawView;
                    ctx.httpMapRawView = true;
                    IRValue* const fieldWrapped = fieldIt->second(ctx, baseForHandler, nullptr, dummyEval);
                    ctx.httpMapRawView = prevRawView;
                    llvm::Value* const fieldVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(fieldWrapped));

                    // Evaluate call args eagerly
                    std::vector<llvm::Value*> argRaw;
                    for (auto& arg : call->args) {
                        IRValue* const av = visitExpression(arg.get());
                        if (av != nullptr) { argRaw.push_back(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(av))); }
                    }

                    // Dispatch map operations on the field value (AimlHttpMap*)
                    llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                    // spec/71 §8: the header maps speak the map vocabulary too.
                    if (subMethod == "put" || subMethod == "contains" || subMethod == "remove" || subMethod == "len") {
                        LOG_ERROR(ctx.fmtLoc(call->sourceNode) + aiml::vocab::retiredMessage(
                            fieldName + "." + subMethod,
                            subMethod == "put" ? "set(k, v)" : subMethod == "contains" ? "has(k)"
                            : subMethod == "remove" ? "delete(k)" : "the property .len"));
                        return ctx.ir_gen->getInt32(0);
                    }
                    // Header names match in any case (RFC 9110 §5.1), parameters and cookies do not.
                    const bool anyCase = fieldName == "headers";
                    const char* const putFn = anyCase ? "aiml_http_header_put" : "aiml_http_map_put";
                    const char* const getFn = anyCase ? "aiml_http_header_get" : "aiml_http_map_get";
                    if (subMethod == "set" && argRaw.size() >= 2) {
                        llvm::Function* fn = ctx.module().getFunction(putFn);
                        if (fn == nullptr) { fn = llvm::Function::Create(
                            llvm::FunctionType::get(ctx.builder.getVoidTy(), {i8p, i8p, i8p}, false),
                            llvm::Function::ExternalLinkage, putFn, ctx.module()); }
                        static_cast<void>(ctx.builder.CreateCall(fn, {fieldVal, argRaw[0], argRaw[1]}));
                        return nullptr;
                    } else if (subMethod == "get" && argRaw.size() >= 1) {
                        llvm::Function* fn = ctx.module().getFunction(getFn);
                        if (fn == nullptr) { fn = llvm::Function::Create(
                            llvm::FunctionType::get(i8p, {i8p, i8p}, false),
                            llvm::Function::ExternalLinkage, getFn, ctx.module()); }
                        llvm::Value* got = ctx.builder.CreateCall(fn, {fieldVal, argRaw[0]});
                        // memV3: the map stores libc strings; the caller binds the result to a
                        // managed string → hand out a managed copy (null stays null).
                        if (ctx.memV3) {
                            got = ctx.builder.CreateCall(ctx.getFunction("aiml_http_str_managed", i8p, {i8p}), {got});
                        }
                        return ctx.ir_gen->wrap(got);
                    } else if (subMethod == "len") {
                        llvm::Function* fn = ctx.module().getFunction("aiml_http_map_len");
                        if (fn == nullptr) { fn = llvm::Function::Create(
                            llvm::FunctionType::get(ctx.builder.getInt32Ty(), {i8p}, false),
                            llvm::Function::ExternalLinkage, "aiml_http_map_len", ctx.module()); }
                        return ctx.ir_gen->wrap(ctx.builder.CreateCall(fn, {fieldVal}));
                    } else {
                        // No other case.
                    }
                    LOG_ERROR(ctx.fmtLoc() + "Unknown chained sub-method: " + subMethod + " on field " + fieldName);
                    return ctx.ir_gen->getInt32(0);
                }
            }

            LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Unknown builtin method: " + methodName + " on " + className);
            return ctx.ir_gen->getInt32(0);
        }
    }

    // buffer<T>: normalize for existing builtinMethods (len, alloc, write, …)
    // and dispatch typed push / get / ptr / byte_len here.
    if (className.rfind("buffer<", 0) == 0 && className.back() == '>') {
        std::string elemName = className.substr(7, className.size() - 8);
        llvm::Type* const elemTy   = ctx.getLLVMType(elemName);
        llvm::Type* const bufTy    = ctx.getLLVMType("buffer");
        llvm::Type* const ptrTy    = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* const buf     = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));

        // Eagerly evaluate args for these methods (once — the fallback handler reuses them)
        std::vector<IRValue*> bArgVals;
        std::map<AIML::AST::Expr*, IRValue*> evaluated;
        for (auto& arg : call->args) {
            IRValue* const v = visitExpression(arg.get());
            evaluated[arg.get()] = v;
            if (v != nullptr) { bArgVals.push_back(v); }
        }

        if (methodName == "push" && !bArgVals.empty()) {
            llvm::Value* v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(bArgVals[0]));
            // Coerce to elem type (e.g. double literal → float)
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
            llvm::Type* const useTy = (elemTy != nullptr) ? elemTy : v->getType();
            BufferImpl::write(ctx, buf, v, useTy);
            return ctx.ir_gen->getInt32(0);

        } else if (methodName == "pop") {
            // spec/71 §1.3: take the last element; an empty buffer raises IndexOutOfBoundsException.
            if (elemTy == nullptr) { LOG_ERROR(ctx.fmtLoc() + "buffer<T>.pop: unknown elem type " + elemName); return ctx.ir_gen->getInt32(0); }
            llvm::DataLayout dl(ctx.module().getDataLayout());
            const uint32_t esz = static_cast<uint32_t>(dl.getTypeAllocSize(elemTy));
            llvm::Value* const szPtr = ctx.builder.CreateStructGEP(bufTy, buf, 0, "sz_ptr");
            llvm::Value* const bytes = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), szPtr, "buf_bytes");
            llvm::Value* const n     = esz > 1 ? ctx.builder.CreateSDiv(bytes, ctx.builder.getInt32(esz), "buf_n") : bytes;
            ListImpl::checkBounds(ctx, ctx.builder.CreateSub(n, ctx.builder.getInt32(1)), n);
            llvm::Value* const newBytes = ctx.builder.CreateSub(bytes, ctx.builder.getInt32(esz), "pop_bytes");
            llvm::Value* const dataFld  = ctx.builder.CreateStructGEP(bufTy, buf, 4, "data_fld");
            llvm::Value* const dataPtr  = ctx.builder.CreateLoad(ptrTy, dataFld, "data_ptr");
            llvm::Value* const elemPtr  = ctx.builder.CreateInBoundsGEP(ctx.builder.getInt8Ty(), dataPtr,
                                        ctx.builder.CreateZExt(newBytes, ctx.builder.getInt64Ty()), "pop_ptr");
            llvm::Value* const val = ctx.builder.CreateLoad(elemTy, elemPtr, "pop_val");
            static_cast<void>(ctx.builder.CreateStore(newBytes, szPtr));
            // the write and read cursors never point past the data
            for (uint32_t fi : {2U, 3U}) {
                llvm::Value* const cp = ctx.builder.CreateStructGEP(bufTy, buf, fi, "cur_ptr");
                llvm::Value* const cv = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), cp, "cur");
                static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateSelect(ctx.builder.CreateICmpSGT(cv, newBytes), newBytes, cv), cp));
            }
            return ctx.ir_gen->wrap(val);

        } else if (methodName == "clear") {
            // spec/71 §1.3: remove all elements; the allocation (.capacity) stays.
            BufferImpl::reset(ctx, buf);
            return ctx.ir_gen->getInt32(0);

        } else if (methodName == "ptr") {
            llvm::Value* const dataFld = ctx.builder.CreateStructGEP(bufTy, buf, 4, "data_fld");
            return ctx.ir_gen->wrap(ctx.builder.CreateLoad(ptrTy, dataFld, "data_ptr"));

        } else if (methodName == "extend" && !bArgVals.empty()) {
            // spec/71 §1.3: extend(other: buffer<T>) — memcpy other's data into this buffer
            llvm::Value* src = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(bArgVals[0]));
            // The argument arrives as the loaded buffer struct, not as its alloca: a GEP
            // on that is invalid IR (seen with tests/test_buffer_typed_surface.aiml).
            // Spill it to a temporary so size and data are read through a pointer.
            if (src != nullptr && !src->getType()->isPointerTy()) {
                llvm::Value* const tmp = ctx.builder.CreateAlloca(src->getType(), nullptr, "append_src");
                static_cast<void>(ctx.builder.CreateStore(src, tmp));
                src = tmp;
            }
            llvm::Value* const srcSzPtr  = ctx.builder.CreateStructGEP(bufTy, src, 0, "src_sz_ptr");
            llvm::Value* const srcSz     = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), srcSzPtr, "src_sz");
            llvm::Value* const srcDataFl = ctx.builder.CreateStructGEP(bufTy, src, 4, "src_data_fld");
            llvm::Value* const srcData   = ctx.builder.CreateLoad(ptrTy, srcDataFl, "src_data");
            // Write each byte via memcpy: get current write pointer
            llvm::Value* const wIdxPtr   = ctx.builder.CreateStructGEP(bufTy, buf, 3, "w_idx_ptr");
            llvm::Value* const wIdx      = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), wIdxPtr, "w_idx");
            llvm::Value* const dataFld   = ctx.builder.CreateStructGEP(bufTy, buf, 4, "data_fld");
            llvm::Value* const dataPtr   = ctx.builder.CreateLoad(ptrTy, dataFld, "data_ptr");
            {   // spec/11: the whole source must fit the allocation, else BufferOverflowException
                llvm::Value* const capPtr = ctx.builder.CreateStructGEP(bufTy, buf, 1, "cap_ptr");
                llvm::Value* const cap    = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), capPtr, "buf_cap");
                llvm::Value* const over   = ctx.builder.CreateICmpSGT(ctx.builder.CreateAdd(wIdx, srcSz), cap, "ext_over");
                AIML::AST::aimlEmitThrowIf(ctx, over, "BufferOverflowException",
                    ctx.builder.CreateGlobalString("buffer.extend: the source does not fit the capacity", "ext_over_msg"));
            }
            llvm::Value* const dstPtr    = ctx.builder.CreateInBoundsGEP(ctx.builder.getInt8Ty(), dataPtr, ctx.builder.CreateZExtOrTrunc(wIdx, ctx.getSizeType()), "dst_ptr");
            llvm::Function* const mcf    = ctx.getFunction("memcpy", ptrTy, {ptrTy, ptrTy, ctx.getSizeType()});
            static_cast<void>(ctx.builder.CreateCall(mcf, {dstPtr, srcData, ctx.builder.CreateZExtOrTrunc(srcSz, ctx.getSizeType())}));
            // Update write index and size
            llvm::Value* const newW = ctx.builder.CreateAdd(wIdx, srcSz, "new_w");
            static_cast<void>(ctx.builder.CreateStore(newW, wIdxPtr));
            llvm::Value* const szPtr  = ctx.builder.CreateStructGEP(bufTy, buf, 0, "sz_ptr");
            llvm::Value* const curSz  = ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), szPtr, "cur_sz");
            llvm::Value* const newSz  = ctx.builder.CreateSelect(ctx.builder.CreateICmpSGT(newW, curSz), newW, curSz);
            static_cast<void>(ctx.builder.CreateStore(newSz, szPtr));
            return ctx.ir_gen->getInt32(0);

        } else {
            // Fall through to normalized builtin dispatch for alloc/write/read/seek/read_versioned
            std::string normName = "buffer";
            auto classIt = ctx.classes.find(normName);
            if (classIt != ctx.classes.end()) {
                auto methodIt = classIt->second.builtinMethods.find(methodName);
                if (methodIt != classIt->second.builtinMethods.end()) {
                    // an argument with side effects (e.g. src.read) must not run twice
                    auto evalExpr = [this, &evaluated](AIML::AST::Expr* e) -> IRValue* {
                        auto hit = evaluated.find(e);
                        return (hit != evaluated.end() && hit->second != nullptr) ? hit->second : this->visitExpression(e);
                    };
                    return methodIt->second(ctx, buf, call, evalExpr);
                }
            }
        }
        LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Unknown method: " + methodName + " on " + className);
        return ctx.ir_gen->getInt32(0);
    }

    // String.to_int() — no args, like len
    if (className == "string" && methodName == "to_int") {
        llvm::Function* atoiFn = ctx.module().getFunction("atoi");
        if (atoiFn == nullptr) { atoiFn = llvm::Function::Create(
            llvm::FunctionType::get(ctx.builder.getInt32Ty(), {ctx.builder.getInt8Ty()->getPointerTo()}, false),
            llvm::Function::ExternalLinkage, "atoi", ctx.module()); }
        llvm::Value* const strPtr = ctx.builder.CreateLoad(ctx.builder.getInt8Ty()->getPointerTo(),
                                                     static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)));
        llvm::Value* const zero = ctx.builder.getInt32(0);
        llvm::Value* const isNull = ctx.builder.CreateIsNull(strPtr, "to_int_null");
        llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const nullBB  = llvm::BasicBlock::Create(ctx.context, "to_int_null_bb", parent);
        llvm::BasicBlock* const okBB    = llvm::BasicBlock::Create(ctx.context, "to_int_ok",      parent);
        llvm::BasicBlock* const mergeBB = llvm::BasicBlock::Create(ctx.context, "to_int_merge",   parent);
        static_cast<void>(ctx.builder.CreateCondBr(isNull, nullBB, okBB));
        ctx.builder.SetInsertPoint(nullBB);
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(okBB);
        llvm::Value* const val = ctx.builder.CreateCall(atoiFn, {strPtr});
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(mergeBB);
        llvm::PHINode* phi = ctx.builder.CreatePHI(ctx.builder.getInt32Ty(), 2, "to_int");
        phi->addIncoming(zero, nullBB);
        phi->addIncoming(val, okBB);
        return ctx.ir_gen->wrap(phi);
    }

    // String.parse_i32() — lazy, null-safe, uses strtol (handles negative, hex-prefix etc.)
    if (className == "string" && methodName == "parse_i32") {
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Function* fn = ctx.module().getFunction("aiml_str_parse_i32");
        if (fn == nullptr) { fn = llvm::Function::Create(
            llvm::FunctionType::get(ctx.builder.getInt32Ty(), {i8p}, false),
            llvm::Function::ExternalLinkage, "aiml_str_parse_i32", ctx.module()); }
        llvm::Value* const strPtr = ctx.builder.CreateLoad(i8p,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)));
        llvm::Value* const isNull = ctx.builder.CreateIsNull(strPtr, "pi32_null");
        llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const nullBB  = llvm::BasicBlock::Create(ctx.context, "pi32_null_bb", parent);
        llvm::BasicBlock* const okBB    = llvm::BasicBlock::Create(ctx.context, "pi32_ok",      parent);
        llvm::BasicBlock* const mergeBB = llvm::BasicBlock::Create(ctx.context, "pi32_merge",   parent);
        static_cast<void>(ctx.builder.CreateCondBr(isNull, nullBB, okBB));
        ctx.builder.SetInsertPoint(nullBB);
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(okBB);
        llvm::Value* const val = ctx.builder.CreateCall(fn, {strPtr});
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(mergeBB);
        llvm::PHINode* phi = ctx.builder.CreatePHI(ctx.builder.getInt32Ty(), 2, "pi32");
        phi->addIncoming(ctx.builder.getInt32(0), nullBB);
        phi->addIncoming(val, okBB);
        return ctx.ir_gen->wrap(phi);
    }

    // String.parse_f32() — lazy, null-safe, uses strtof
    if (className == "string" && methodName == "parse_f32") {
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Function* fn = ctx.module().getFunction("aiml_str_parse_f32");
        if (fn == nullptr) { fn = llvm::Function::Create(
            llvm::FunctionType::get(ctx.builder.getFloatTy(), {i8p}, false),
            llvm::Function::ExternalLinkage, "aiml_str_parse_f32", ctx.module()); }
        llvm::Value* const strPtr = ctx.builder.CreateLoad(i8p,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)));
        llvm::Value* const isNull = ctx.builder.CreateIsNull(strPtr, "pf32_null");
        llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const nullBB  = llvm::BasicBlock::Create(ctx.context, "pf32_null_bb", parent);
        llvm::BasicBlock* const okBB    = llvm::BasicBlock::Create(ctx.context, "pf32_ok",      parent);
        llvm::BasicBlock* const mergeBB = llvm::BasicBlock::Create(ctx.context, "pf32_merge",   parent);
        static_cast<void>(ctx.builder.CreateCondBr(isNull, nullBB, okBB));
        ctx.builder.SetInsertPoint(nullBB);
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(okBB);
        llvm::Value* const val = ctx.builder.CreateCall(fn, {strPtr});
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(mergeBB);
        llvm::PHINode* phi = ctx.builder.CreatePHI(ctx.builder.getFloatTy(), 2, "pf32");
        phi->addIncoming(llvm::ConstantFP::get(ctx.builder.getFloatTy(), 0.0), nullBB);
        phi->addIncoming(val, okBB);
        return ctx.ir_gen->wrap(phi);
    }

    // String.parse_f64() — lazy, null-safe, uses strtod (spec/09).  parse_f32 + { cast: [.., f64] }
    // cannot replace it: the f32 parse already dropped every digit past the 8th.
    if (className == "string" && methodName == "parse_f64") {
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* const f64Ty = ctx.builder.getDoubleTy();
        llvm::Function* fn = ctx.module().getFunction("aiml_str_parse_f64");
        if (fn == nullptr) { fn = llvm::Function::Create(
            llvm::FunctionType::get(f64Ty, {i8p}, false),
            llvm::Function::ExternalLinkage, "aiml_str_parse_f64", ctx.module()); }
        llvm::Value* const strPtr = ctx.builder.CreateLoad(i8p,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)));
        llvm::Value* const isNull = ctx.builder.CreateIsNull(strPtr, "pf64_null");
        llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const nullBB  = llvm::BasicBlock::Create(ctx.context, "pf64_null_bb", parent);
        llvm::BasicBlock* const okBB    = llvm::BasicBlock::Create(ctx.context, "pf64_ok",      parent);
        llvm::BasicBlock* const mergeBB = llvm::BasicBlock::Create(ctx.context, "pf64_merge",   parent);
        static_cast<void>(ctx.builder.CreateCondBr(isNull, nullBB, okBB));
        ctx.builder.SetInsertPoint(nullBB);
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(okBB);
        llvm::Value* const val = ctx.builder.CreateCall(fn, {strPtr});
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(mergeBB);
        llvm::PHINode* phi = ctx.builder.CreatePHI(f64Ty, 2, "pf64");
        phi->addIncoming(llvm::ConstantFP::get(f64Ty, 0.0), nullBB);
        phi->addIncoming(val, okBB);
        return ctx.ir_gen->wrap(phi);
    }

    // String.len (lazy — needs only the alloca, no args)
    if (className == "string" && methodName == "len") {
        // size_t = target pointer-width int (i32 on WASM, i64 on x86_64).
        llvm::Type* const sizeTy = ctx.module().getDataLayout().getIntPtrType(ctx.context);
        llvm::Function* strlenFunc = ctx.module().getFunction("strlen");
        if (strlenFunc == nullptr) { strlenFunc = llvm::Function::Create(llvm::FunctionType::get(sizeTy, {ctx.builder.getInt8Ty()->getPointerTo()}, false), llvm::Function::ExternalLinkage, "strlen", ctx.module()); }
        llvm::Value* const strPtr = ctx.builder.CreateLoad(ctx.builder.getInt8Ty()->getPointerTo(), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)));
        // Null-safe: if strPtr is null, return 0
        llvm::Value* const isNull = ctx.builder.CreateIsNull(strPtr, "str_is_null");
        llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
        llvm::BasicBlock* const nullBB  = llvm::BasicBlock::Create(ctx.context, "str_len_null",  parent);
        llvm::BasicBlock* const okBB    = llvm::BasicBlock::Create(ctx.context, "str_len_ok",    parent);
        llvm::BasicBlock* const mergeBB = llvm::BasicBlock::Create(ctx.context, "str_len_merge", parent);
        static_cast<void>(ctx.builder.CreateCondBr(isNull, nullBB, okBB));
        ctx.builder.SetInsertPoint(nullBB);
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(okBB);
        llvm::Value* const lenN  = ctx.builder.CreateCall(strlenFunc, {strPtr});
        llvm::Value* const len32 = ctx.builder.CreateSExtOrTrunc(lenN, ctx.builder.getInt32Ty());
        static_cast<void>(ctx.builder.CreateBr(mergeBB));
        ctx.builder.SetInsertPoint(mergeBB);
        llvm::PHINode* phi = ctx.builder.CreatePHI(ctx.builder.getInt32Ty(), 2, "str_len");
        phi->addIncoming(ctx.builder.getInt32(0), nullBB);
        phi->addIncoming(len32, okBB);
        return ctx.ir_gen->wrap(phi);
    }

    // Reset Kv-dispatch tracking flags. They're set inside the get/get_copy
    // branch below so visitDeclStmt can validate the decl-type pairing.
    ctx.kvGetCopy = false;
    ctx.kvGetCalled = false;
    ctx.kvGetValueType.clear();

    if (className.rfind("list<", 0) == 0 && methodName == "extend" && call->args.size() == 1 &&
        (dynamic_cast<BufferLiteralExpr*>(call->args[0].get())) != nullptr) {
             // spec/71 §1.3: extend([a, b, …]) — the literal is checked against .capacity as a
             // whole (F71-2), then appended element by element through the ordinary push.
             auto* lit = static_cast<BufferLiteralExpr*>(call->args[0].get());
             llvm::Value* dl = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
             ListImpl::checkCapacityLazy(ctx, dl, [&]() {
                 return ctx.builder.CreateAdd(ListImpl::getSize(ctx, dl),
                                              ctx.builder.getInt32(static_cast<int32_t>(lit->elements.size())), "cap_ext_lit"); });
             std::string recv = call->functionName.substr(0, call->functionName.rfind('.'));
             for (auto& elem : lit->elements) {
                 if (!elem) { continue; }
                 CallExpr pushCall(recv + ".push");
                 pushCall.sourceNode = call->sourceNode;
                 pushCall.args.push_back(std::move(elem));
                 static_cast<void>(visitExpression(&pushCall));
                 elem = std::move(pushCall.args[0]);
             }
             return nullptr;
         }

    // Eagerly evaluate arguments for collection and class methods.
    const auto methodSignature = resolveCallSignature(call->functionName);
    std::vector<IRValue*> argVals;
    for (auto& arg : call->args) {
        IRValue* const val = visitExpression(arg.get());
        if (val != nullptr) {
            argVals.push_back(val);
            if (methodSignature.valid) { trackCallArgument(arg.get(), val); }
        } else { return ctx.ir_gen->getInt32(0); }
    }

    // String methods (substr, starts_with, index_of, lower, trim, replace, split)
    if (className == "string") {
        llvm::Value* const strPtr = ctx.builder.CreateLoad(ctx.builder.getInt8Ty()->getPointerTo(),
                                                     static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)));
        // spec/61 §7: a string method that returns a FRESH owned aiml string (substr/lower/upper/title/
        // trim/replace — all via aiml_str_* with an rc=1 header, no other owner) must register the
        // result as an owned stmt-temp. Otherwise the managed-string decl-init normalisation treats it
        // as a BORROW and increfs it (rc 1→2, the slot's scope-drop only decrements to 1) → the original
        // ref leaks. Registered → a binding local MOVES it (one ref, freed by its drop), an unbound
        // transient is decref'd at statement end. (starts_with/index_of return i32; split returns a list.)
        auto ownStr = [&](llvm::Value* fresh) -> IRValue* {
            if (ctx.lifetimeDropsEnabled && !ctx.stmtTempStack.empty()) {
                aimlTrackStringTemp(ctx, fresh);
            }
            return ctx.ir_gen->wrap(fresh);
        };
        if (methodName == "substr") {
            // size_t = platform pointer-width int (i32 on WASM, i64 on x86_64).
            // Linking against libc strndup with hardcoded i64 trips wasm-ld's
            // signature-mismatch check on the WASM target.
            llvm::Type* const sizeTy = ctx.module().getDataLayout().getIntPtrType(ctx.context);
            llvm::Value* const start = ctx.builder.CreateSExtOrTrunc(
                static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])), sizeTy);
            llvm::Value* const offsetPtr = ctx.builder.CreateGEP(ctx.builder.getInt8Ty(), strPtr, start);
            // spec/61 §7: substr must return a REFCOUNTED string (aiml_str_alloc header at ptr-8).
            // Raw strndup/strdup gave a header-less string; binding it increfs/decrefs → reads/frees
            // (ptr-8) of an unowned block → heap corruption (test_ability_text `cost.substr`, rc139).
            // aiml_str_ndup/aiml_str_dup allocate the STRN header (size_t len matches the ABI).
            if (argVals.size() >= 2) {
                llvm::Function* const ndupFn = ctx.getFunction("aiml_str_ndup",
                    ctx.builder.getInt8Ty()->getPointerTo(),
                    {ctx.builder.getInt8Ty()->getPointerTo(), sizeTy});
                llvm::Value* const lenN = ctx.builder.CreateSExtOrTrunc(
                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1])), sizeTy);
                return ownStr(ctx.builder.CreateCall(ndupFn, {offsetPtr, lenN}));
            } else {
                llvm::Function* const dupFn = ctx.getFunction("aiml_str_dup",
                    ctx.builder.getInt8Ty()->getPointerTo(),
                    {ctx.builder.getInt8Ty()->getPointerTo()});
                return ownStr(ctx.builder.CreateCall(dupFn, {offsetPtr}));
            }
        } else if (methodName == "starts_with") {
            // starts_with(prefix) → i32 (1 or 0)
            // size_t must match target ABI: i32 on WASM, i64 on x86_64.
            llvm::Type* const sizeTy = ctx.module().getDataLayout().getIntPtrType(ctx.context);
            llvm::Function* strncmpFn = ctx.module().getFunction("strncmp");
            if (strncmpFn == nullptr) { strncmpFn = llvm::Function::Create(
                llvm::FunctionType::get(ctx.builder.getInt32Ty(),
                    {ctx.builder.getInt8Ty()->getPointerTo(), ctx.builder.getInt8Ty()->getPointerTo(), sizeTy}, false),
                llvm::Function::ExternalLinkage, "strncmp", ctx.module()); }
            llvm::Function* strlenFn = ctx.module().getFunction("strlen");
            if (strlenFn == nullptr) { strlenFn = llvm::Function::Create(
                llvm::FunctionType::get(sizeTy, {ctx.builder.getInt8Ty()->getPointerTo()}, false),
                llvm::Function::ExternalLinkage, "strlen", ctx.module()); }
            llvm::Value* const prefix = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* const prefixLen = ctx.builder.CreateCall(strlenFn, {prefix});
            llvm::Value* const cmp = ctx.builder.CreateCall(strncmpFn, {strPtr, prefix, prefixLen});
            llvm::Value* const eq = ctx.builder.CreateICmpEQ(cmp, ctx.builder.getInt32(0));
            return ctx.ir_gen->wrap(ctx.builder.CreateZExt(eq, ctx.builder.getInt32Ty()));
        } else if (methodName == "ends_with") {
            // ends_with(suffix) → i32 (1 or 0)
            llvm::Type* const sizeTy = ctx.module().getDataLayout().getIntPtrType(ctx.context);
            llvm::Function* strncmpFn = ctx.module().getFunction("strncmp");
            if (strncmpFn == nullptr) { strncmpFn = llvm::Function::Create(
                llvm::FunctionType::get(ctx.builder.getInt32Ty(),
                    {ctx.builder.getInt8Ty()->getPointerTo(), ctx.builder.getInt8Ty()->getPointerTo(), sizeTy}, false),
                llvm::Function::ExternalLinkage, "strncmp", ctx.module()); }
            llvm::Function* strlenFn = ctx.module().getFunction("strlen");
            if (strlenFn == nullptr) { strlenFn = llvm::Function::Create(
                llvm::FunctionType::get(sizeTy, {ctx.builder.getInt8Ty()->getPointerTo()}, false),
                llvm::Function::ExternalLinkage, "strlen", ctx.module()); }
            llvm::Value* const suffix = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* const strLen = ctx.builder.CreateCall(strlenFn, {strPtr});
            llvm::Value* const suffixLen = ctx.builder.CreateCall(strlenFn, {suffix});
            // if suffixLen > strLen → 0
            llvm::Value* const tooLong = ctx.builder.CreateICmpUGT(suffixLen, strLen);
            llvm::Value* const offset = ctx.builder.CreateSub(strLen, suffixLen);
            llvm::Value* const tailPtr = ctx.builder.CreateGEP(ctx.builder.getInt8Ty(), strPtr, {offset});
            llvm::Value* const cmp = ctx.builder.CreateCall(strncmpFn, {tailPtr, suffix, suffixLen});
            llvm::Value* const eq = ctx.builder.CreateICmpEQ(cmp, ctx.builder.getInt32(0));
            llvm::Value* const match = ctx.builder.CreateZExt(eq, ctx.builder.getInt32Ty());
            llvm::Value* const result = ctx.builder.CreateSelect(tooLong, ctx.builder.getInt32(0), match);
            return ctx.ir_gen->wrap(result);
        } else if (methodName == "index_of" || methodName == "contains") {
            // index_of(needle) → i32 (-1 if not found); contains(needle) → i32 1/0 (spec/09 F09-30)
            llvm::Function* strstrFn = ctx.module().getFunction("strstr");
            if (strstrFn == nullptr) { strstrFn = llvm::Function::Create(
                llvm::FunctionType::get(ctx.builder.getInt8Ty()->getPointerTo(),
                    {ctx.builder.getInt8Ty()->getPointerTo(), ctx.builder.getInt8Ty()->getPointerTo()}, false),
                llvm::Function::ExternalLinkage, "strstr", ctx.module()); }
            llvm::Value* const needle = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* const found = ctx.builder.CreateCall(strstrFn, {strPtr, needle});
            llvm::Value* const isNull = ctx.builder.CreateICmpEQ(found, llvm::ConstantPointerNull::get(ctx.builder.getInt8Ty()->getPointerTo()));
            if (methodName == "contains") {
                return ctx.ir_gen->wrap(ctx.builder.CreateZExt(ctx.builder.CreateNot(isNull), ctx.builder.getInt32Ty()));
            }
            llvm::Value* const offset = ctx.builder.CreatePtrDiff(ctx.builder.getInt8Ty(), found, strPtr);
            // ptrdiff_t is platform-width — SExtOrTrunc handles both i32 (WASM) and i64 (x86_64).
            llvm::Value* const offset32 = ctx.builder.CreateSExtOrTrunc(offset, ctx.builder.getInt32Ty());
            llvm::Value* const result = ctx.builder.CreateSelect(isNull, ctx.builder.getInt32(-1), offset32);
            return ctx.ir_gen->wrap(result);
        } else if (methodName == "lower") {
            // lower() -> string — aiml_str_lower(str)
            llvm::Function* const fn = ctx.getFunction("aiml_str_lower",
                ctx.builder.getInt8Ty()->getPointerTo(),
                {ctx.builder.getInt8Ty()->getPointerTo()});
            return ownStr(ctx.builder.CreateCall(fn, {strPtr}));
        } else if (methodName == "upper") {
            // upper() -> string — aiml_str_upper(str)
            llvm::Function* const fn = ctx.getFunction("aiml_str_upper",
                ctx.builder.getInt8Ty()->getPointerTo(),
                {ctx.builder.getInt8Ty()->getPointerTo()});
            return ownStr(ctx.builder.CreateCall(fn, {strPtr}));
        } else if (methodName == "title") {
            // title() -> string — aiml_str_title(str)
            // Capitalize first char of every word (separators: whitespace,
            // `-`, `_`); lowercase the rest.  Useful for snake_case →
            // display-label conversion.
            llvm::Function* const fn = ctx.getFunction("aiml_str_title",
                ctx.builder.getInt8Ty()->getPointerTo(),
                {ctx.builder.getInt8Ty()->getPointerTo()});
            return ownStr(ctx.builder.CreateCall(fn, {strPtr}));
        } else if (methodName == "trim") {
            // trim() -> string — aiml_str_trim(str)
            llvm::Function* const fn = ctx.getFunction("aiml_str_trim",
                ctx.builder.getInt8Ty()->getPointerTo(),
                {ctx.builder.getInt8Ty()->getPointerTo()});
            return ownStr(ctx.builder.CreateCall(fn, {strPtr}));
        } else if (methodName == "replace") {
            // replace(old, new) -> string — aiml_str_replace(str, old, new)
            if (argVals.size() < 2) { return ctx.ir_gen->getInt32(0); }
            llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
            llvm::Function* const fn = ctx.getFunction("aiml_str_replace", i8p, {i8p, i8p, i8p});
            llvm::Value* const oldV = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* const newV = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
            return ownStr(ctx.builder.CreateCall(fn, {strPtr, oldV, newV}));
        } else if (methodName == "split") {
            // split(delimiter) -> list<string>
            if (argVals.empty()) { return ctx.ir_gen->getInt32(0); }
            llvm::Type* const i8p   = ctx.builder.getInt8Ty()->getPointerTo();
            llvm::Type* const i32ty = ctx.builder.getInt32Ty();
            llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);

            llvm::Function* const fillFn = ctx.getFunction("aiml_str_split_fill", i32ty, {i8p, i8p, ptrTy});
            llvm::Value* const delimV = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            // spec/61 §5 (memV3): a `list<string>` local is a refcounted HANDLE freed via
            // aiml_list_handle_release. `split` must return a real HEAP handle — returning a pointer
            // to a STACK alloca made the binding local "own" stack memory, so its scope-drop released
            // a stack pointer (garbage rc header → free of the stack) → non-deterministic heap
            // corruption (test_auth_helpers / validate_email `.split` rc134/rc139). The handle IS the
            // {size,cap,data} struct pointer, so aiml_str_split_fill writes into it unchanged.
            if (ctx.memV3) {
                llvm::Function* const nw = ctx.getFunction("aiml_list_handle_new", i8p, {});
                llvm::Value* const handle = ctx.builder.CreateCall(nw, {}, "split_handle");
                ListImpl::initList(ctx, handle, i8p, 8);
                static_cast<void>(ctx.builder.CreateCall(fillFn, {strPtr, delimV, handle}));
                return ctx.ir_gen->wrap(handle);
            }
            llvm::StructType* const listTy = ListImpl::getListStructType(ctx);
            llvm::Value* const listAlloca  = ctx.createEntryAlloca(listTy, "split_alloca");
            ListImpl::initList(ctx, listAlloca, i8p, 8);
            static_cast<void>(ctx.builder.CreateCall(fillFn, {strPtr, delimV, listAlloca}));

            return ctx.ir_gen->wrap(listAlloca);
        } else {
            // No other case.
        }
    }

    // cascade<X> shares the list<i32> layout — normalize before dispatching
    // list methods (push / pop / get / len / …).
    if (className.rfind("cascade<", 0) == 0 && className.back() == '>') {
        className = "list<i32>";
    }

    // List Methods
    if (className.find("list<") == 0) {
         std::string listElemName = className.substr(5, className.length() - 6);
         llvm::Type* const llvmListElemType = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(listElemName)));
         // spec/71 §1.3 + spec/61 §5.4: `{ at: [vals, i] }` on a value list<M> is a borrow of the
         // element.  Pushed into a list<ref<M>> / list<ptr<M>> it is that element's ADDRESS (what
         // the retired `vals.get(i)` handed out) — not the loaded struct bytes.
         if (methodName == "push" && !call->args.empty() &&
             (listElemName.rfind("ref<", 0) == 0 || listElemName.rfind("ptr<", 0) == 0) && listElemName.back() == '>') {
             if (auto* const ax = dynamic_cast<AtExpr*>(call->args[0].get()); ax != nullptr) {
                 std::string pointee = listElemName.substr(4, listElemName.size() - 5);
                 std::string lvType;
                 IRValue* const addr = emitLValueAddress(ax, lvType);
                 if (addr != nullptr && lvType == pointee) {
                     ListImpl::push(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(addr)));
                     return nullptr;
                 }
             }
         }
         if (methodName == "push" && argVals.size() > 0) {
             // spec/61 §6.2/§10: a pointer expression (ptr<T>/ref<T>/shared<T>, e.g. { call: [make]}
             // or { call: [list.get, i] } or a member) MUST NOT be pushed into a VALUE list<Model> —
             // the element slot is an inline value, so the pointer would be stored as struct bytes /
             // duplicate a unique owner (double-free). Reject at compile time (test_ptr_call/member_
             // push_into_value_list_error, test_list_model_nested_get_push_repro). The check catches
             // Call/Member/At exprs the VariableExpr-only move check missed.
             // A method call returning the element model BY VALUE comes back as its sret slot
             // pointer; it is a fresh value (§5.4 push = copy/move in), loaded below.
             bool valueCallResult = false;
             if (!call->args.empty() && ctx.classes.count(listElemName) != 0
                 && !ctx.classes[listElemName].isBuiltin && ctx.classes[listElemName].type != nullptr
                 && !ctx.isRefcountModel(listElemName)) {
                 // Resolve the pushed expression's static type (the cases that yield a pointer):
                 //   user fn call → its return type; recv.get/at/first/last on a list<Model> → ptr<M>;
                 //   member access base.field → the field's declared type.
                 std::string argTy;
                 Expr* const ax = call->args[0].get();
                 if (auto* const ce = dynamic_cast<CallExpr*>(ax); ce != nullptr) {
                     const std::string& fn = ce->functionName;
                     const size_t dp = fn.rfind('.');
                     if (dp == std::string::npos) {
                         if (auto* const fi = resolveFunction(fn); fi != nullptr) { argTy = fi->returnTypeName; }
                     } else {
                         std::string recv = fn.substr(0, dp);
                         std::string meth = fn.substr(dp + 1);
                         if ((meth == "get" || meth == "at" || meth == "first" || meth == "last")) {
                             if (Symbol* const rs = resolveVariable(recv); rs != nullptr) {
                                 const std::string& rt = rs->typeName;
                                 if (rt.rfind("list<", 0) == 0 && rt.back() == '>') {
                                     std::string el = rt.substr(5, rt.size() - 6);
                                     if (ctx.classes.count(el) != 0 && !ctx.isRefcountModel(el)) { argTy = "ptr<" + el + ">"; }
                                 }
                             }
                         } else {
                             auto sig = resolveCallSignature(fn);
                             if (sig.valid) { argTy = sig.returnType; }
                         }
                     }
                     valueCallResult = (argTy == listElemName);
                 } else if (auto* const ve = dynamic_cast<VariableExpr*>(ax); ve != nullptr) {
                     std::string nm = ve->name;
                     const size_t dot = nm.find('.');
                     if (dot != std::string::npos) {
                         Symbol* const bs = resolveVariable(nm.substr(0, dot));
                         std::string field = nm.substr(dot + 1);
                         if (bs != nullptr && field.find('.') == std::string::npos && ctx.classes.count(bs->typeName) != 0) {
                             auto& mm = ctx.classes[bs->typeName].members;
                             auto mit = mm.find(field);
                             if (mit != mm.end()) { argTy = mit->second.typeName; }
                         }
                     }
                 } else {
                     // No other case.
                 }
                 if (argTy.rfind("ptr<", 0) == 0 || argTy.rfind("ref<", 0) == 0
                     || argTy.rfind("shared<", 0) == 0) {
                     LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "cannot push a pointer expression of type '"
                         + argTy + "' into a value list<" + listElemName + ">: the element slot is an "
                         "inline value, so this would store a pointer instead of a value. Push a value "
                         "(dereference { '?': [x] } / materialise / clone the pointee) or declare the list "
                         "as list<ptr<" + listElemName + ">> (§6.2/§10). (spec/49 §17)");
                     return ctx.ir_gen->getInt32(0);
                 }
             }
             // spec/61 §5.4: `list<ptr<T>>.push(x)` MOVES an OWNING ptr<T> in. A BORROW — a `.get`/`.at`
             // read (which yields a ref<T>, not an owner) or a ref<T> variable — must NOT be pushed: the
             // list would later free a box it does not own (double-free at teardown, the
             // test_list_model_push_value_and_pointer crash). To alias borrows use `list<ref<T>>`; to
             // hand an owner over use `pop`/`take` or a `{ new }`/producer result.
             if (!call->args.empty() && listElemName.rfind("ptr<", 0) == 0) {
                 Expr* const ax = call->args[0].get();
                 std::string why;
                 if (auto* const ce = dynamic_cast<CallExpr*>(ax); ce != nullptr) {
                     const size_t dp = ce->functionName.rfind('.');
                     std::string sn = (dp == std::string::npos) ? ce->functionName : ce->functionName.substr(dp + 1);
                     if (sn == "get" || sn == "at" || sn == "first" || sn == "last") {
                         why = "a '" + sn + "' read yields a ref<T> borrow";
                     }
                 } else if (auto* const ve = dynamic_cast<VariableExpr*>(ax); ve != nullptr) {
                     if (ve->name.find('.') == std::string::npos) {
                         if (Symbol* const rs = resolveVariable(ve->name); rs != nullptr) {
                             if (rs->typeName.rfind("ref<", 0) == 0) {
                                 why = "'" + ve->name + "' is a ref<T> borrow";
                             }
                         }
                     }
                 } else {
                     // no other case
                 }
                 if (!why.empty()) {
                     std::string inner = listElemName.substr(4, listElemName.size() - 5);
                     LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "cannot push a borrow into list<" + listElemName +
                         ">: " + why + ", but the list owns unique ptr<" + inner + "> boxes (it would free a "
                         "box it does not own → double-free). Use list<ref<" + inner + ">> to hold borrows, "
                         "or move an owner in via pop/take or a { new }/producer result (§5.4).");
                     return ctx.ir_gen->getInt32(0);
                 }
             }
             llvm::Value* pushVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
             // spec/61 §5.7 (memV3): a NESTED CONTAINER element (list<list<T>>, list<map<…>>,
             // list<buffer>) stores the inner container's HANDLE (a pointer). push CO-OWNS it →
             // incref the inner handle and store the pointer; the source keeps its own handle
             // (share, aliasing — §5.7). The source is a container local, so read its slot directly
             // (the by-ref deref would give the {size,cap,data} struct, not the handle pointer).
             if (ctx.memV3 && ctx.isMemV3ContainerHandle(listElemName)) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* hp = nullptr;
                 if (auto* const ve = dynamic_cast<VariableExpr*>(call->args[0].get()); ve != nullptr) {
                     if (Symbol* const s = resolveVariable(ve->name); s != nullptr) {
                         llvm::Value* const slot = (s->ir_alloca_inst != nullptr)
                             ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(s->ir_alloca_inst)) : s->alloca_inst;
                         if (slot != nullptr) { hp = ctx.builder.CreateLoad(i8p, slot, "push_innerh"); }
                     }
                 }
                 if (hp == nullptr) { hp = (pushVal != nullptr && pushVal->getType() == i8p) ? pushVal
                              : (pushVal != nullptr ? ctx.builder.CreateBitCast(pushVal, i8p, "push_innerh_c") : nullptr); }
                 if (hp != nullptr) {
                     const char* const incF = (listElemName.rfind("map<", 0) == 0) ? "aiml_map_handle_incref"
                         : (listElemName == "buffer" || listElemName.rfind("buffer<", 0) == 0) ? "aiml_buffer_handle_incref"
                         : "aiml_list_handle_incref";
                     if (!isOwningContainerCall(call->args[0].get(), listElemName)) {   // call result: move in
                         static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(incF, ctx.builder.getVoidTy(), {i8p}), { hp }));
                     }
                     ListImpl::push(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), hp);
                 }
                 return nullptr;
             }
             // AIML v2 P3: a list<Model> stores %M* REFERENCES (stride 8). push increfs the object
             // and stores the pointer; the source keeps its own reference (share, not move) — the
             // element's decref (list-free / remove / idx-overwrite) balances this incref. No
             // deep-copy: the object is shared, in-place mutation is visible through every holder.
             if (ctx.isRefcountModel(listElemName) && pushVal != nullptr) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* const objp = (pushVal->getType() == i8p) ? pushVal
                                     : ctx.builder.CreateBitCast(pushVal, i8p, "push_modelptr");
                 llvm::Function* const inc = ctx.getFunction("aiml_model_incref", ctx.builder.getVoidTy(), {i8p});
                 static_cast<void>(ctx.builder.CreateCall(inc, { objp }));
                 ListImpl::push(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), objp);
                 return nullptr;
             }
             // spec/61 §7.0 — VALUE-MODEL element (struct with heap fields): a plain shallow store
             // shares the source model's inner heap. If the source is a MOVABLE owned local (a fresh
             // get_copy/no-init model whose scope-drop is still live), MOVE it (shallow + consume the
             // drop — cheap, current fast path). Otherwise (an `at`-expr, member/param field, or a
             // local already moved into another container) DEEP-COPY the model into an independent
             // slot, so the owner drops don't double-free a shared inner heap (the list<Model>
             // double-free / 9rooms WASM client crash). Only value models — ptr<>/scalar/string
             // elements keep their existing paths.
             if (ctx.lifetimeDropsEnabled && llvmListElemType != nullptr && llvmListElemType->isStructTy() && pushVal != nullptr) {
                 auto eci = ctx.classes.find(listElemName);
                 const bool modelElem = eci != ctx.classes.end() && !eci->second.isBuiltin
                     && eci->second.hasHeapFields && eci->second.serNodesVar != nullptr && eci->second.type != nullptr
                     && !(llvm::cast<llvm::StructType>(llvmListElemType)->hasName()
                          && llvm::cast<llvm::StructType>(llvmListElemType)->getName().starts_with("AimlFatPtr_"));
                 if (modelElem) {
                     // MOVABLE owned local: a plain-local model whose kind-0 scope-drop is still live
                     // (a fresh get_copy/no-init not yet moved). Those MOVE (cheap shallow store +
                     // consume the drop) via the fallthrough below. Everything else (an at/get element
                     // pointer, a member/param field, or a local already moved) DEEP-COPIES here so the
                     // list element owns an INDEPENDENT heap (no shared-inner-heap double-free).
                     bool moveOwned = false;
                     if (auto* const ve = dynamic_cast<VariableExpr*>(call->args[0].get()); ve != nullptr) {
                         if (ve->name.find('.') == std::string::npos && ve->name.find('<') == std::string::npos) {
                             if (Symbol* const s = resolveVariable(ve->name); s != nullptr) {
                                 llvm::Value* const a = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
                                     s->ir_alloca_inst != nullptr ? s->ir_alloca_inst : ctx.ir_gen->wrap(s->alloca_inst)));
                                 // spec/61: the shallow-MOVE fast path (store the struct into the element
                                 // and consumeLocalDrop the source) is sound only when the push DOMINATES
                                 // the source's scope exit — i.e. the push and the decl sit in the SAME
                                 // innermost block, so the source's still-live kind-0 drop is in the
                                 // TOPMOST cleanup frame. If the drop lives in an OUTER frame the push is
                                 // inside a nested/conditional block (e.g. an `if` in a loop body):
                                 // consumeLocalDrop erases the drop from every frame, so on the paths that
                                 // skip the push the source leaks (its whole heap — observed as ~1 model +
                                 // its card_ids/strings per iteration in DeckService.list). Fall back to
                                 // DEEP-COPY there: the source keeps its drop and is freed at its own scope
                                 // exit, while the list element owns an INDEPENDENT heap (no double-free).
                                 if (a != nullptr && !ctx.cleanupStack.empty()) {
                                     for (auto& d : ctx.cleanupStack.back()) {
                                         if (d.addr == a && d.kind == 0) { moveOwned = true; break; }
                                     }
                                 }
                             }
                         }
                     } else if (auto* const ce = dynamic_cast<CallExpr*>(call->args[0].get()); ce != nullptr) {
                         // spec/61 §5.4: a FRESH owned result (producer / clone / copy / deserialize)
                         // has no other owner — a genuine move source. Deep-copying it orphaned the
                         // temp's heap (tests/lifetime/67, 9rooms players.push(player_to_mock(...))).
                         const std::string& fn = ce->functionName;
                         const size_t dp = fn.rfind('.');
                         std::string sn = (dp == std::string::npos) ? fn : fn.substr(dp + 1);
                         if (fn == "sys.clone" || fn == "sys.copy" || fn == "sys.deserialize"
                             || ctx.ownsReturnMatches(sn, listElemName)) {
                             moveOwned = true;
                         }
                     } else {
                         // no other case
                     }
                     if (!moveOwned) {
                         // Source address for the deep-copy: pushVal is either already an element
                         // pointer (get/at on a struct list) or a loaded struct value — spill the
                         // latter to a temp alloca so aiml_ser_deep_copy can read its inner pointers.
                         llvm::Value* srcAddr = nullptr;
                         if (pushVal->getType()->isPointerTy()) {
                             srcAddr = pushVal;
                         } else {
                             llvm::AllocaInst* const tmp = ctx.createEntryAlloca(llvmListElemType, "push_src");
                             static_cast<void>(ctx.builder.CreateStore(pushVal, tmp));
                             srcAddr = tmp;
                         }
                         ListImpl::pushDeepCopyModel(ctx,
                             static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                             srcAddr, llvmListElemType,
                             eci->second.serNodesVar, eci->second.serNodesCount);
                         return nullptr;
                     }
                 }
             }
             // spec/61 §8: a list<string> now OWNS its elements via a dup at the push site (below),
             // so a STRING element is a pure BORROW — the caller keeps its scope-drop / stmt-temp and
             // frees its own copy, no matter how many frames away it was built (the event_log
             // log_event(msg)→lines.push(msg) helper-indirection: the real owner is the caller's
             // interpolation temp, out of reach of consumeLocalDrop here). Non-string elements keep
             // MOVE semantics: the list stores them raw, so consume the source's still-live drop.
             if (listElemName != "string") {
                 // spec/61 (A3): pushing a local moves it into the container → do not drop it.
                 if (!call->args.empty()) { consumeLocalDrop(call->args[0].get()); }
                 consumeStringTemp(pushVal);
             }
             // Reject pointer representations in aggregate VALUE lists, regardless
             // of the argument AST shape (variable, member, nested get/call).
             // get() returns an element pointer for structs; passing it through
             // would make ListImpl::push allocate/store pointer-sized elements.
             // Interface fat pointers retain their existing upcast path below.
             const bool aggregateValue = llvmListElemType != nullptr && llvmListElemType->isStructTy();
             const bool interfaceValue = aggregateValue &&
                 llvm::cast<llvm::StructType>(llvmListElemType)->hasName() &&
                 llvm::cast<llvm::StructType>(llvmListElemType)->getName().starts_with("AimlFatPtr_");
             if (aggregateValue && !interfaceValue && valueCallResult && pushVal != nullptr
                 && pushVal->getType()->isPointerTy()) {
                 pushVal = ctx.builder.CreateLoad(llvmListElemType, pushVal, "push_callval");
             }
             if (aggregateValue && !interfaceValue && pushVal != nullptr && pushVal->getType()->isPointerTy()) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                     "list<" + listElemName + ">.push() got a pointer instead of a value: "
                     "storing pointer-sized elements would corrupt the list layout. "
                     "Copy/dereference the element into a local " + listElemName +
                     " value before push(), or use list<ptr<" + listElemName + ">>.");
                 return nullptr;
             }
             // Interface upcast for push(ptr<Concrete>) when list elem = ptr<Interface>.
             // Without this step an 8-byte class ptr lands in a 16-byte
             // fat-pointer slot — the following 8 bytes (vtable) are garbage,
             // and the later `at` + dispatch corrupts the heap.
             // Mirrors the identical pattern in map.put below.
             if (llvmListElemType != nullptr && llvmListElemType->isStructTy() &&
                 llvm::cast<llvm::StructType>(llvmListElemType)->hasName() &&
                 llvm::cast<llvm::StructType>(llvmListElemType)->getName().starts_with("AimlFatPtr_")) {
                 if ((dynamic_cast<NewExpr*>(call->args[0].get())) != nullptr) {
                     // a fresh `{ new: Concrete }` box: upcast it directly (the list owns it)
                     llvm::Value* const fat = buildInterfaceUpcast(pushVal, declaredTypeOfExpr(call->args[0].get()),
                                                             llvm::cast<llvm::StructType>(llvmListElemType));
                     if (fat != nullptr) { pushVal = fat; }
                 } else if (auto* const varExpr = dynamic_cast<VariableExpr*>(call->args[0].get()); varExpr != nullptr) {
                     if (Symbol* const srcSym = resolveVariable(varExpr->name); srcSym != nullptr) {
                         std::string srcTy = srcSym->typeName;
                         const bool srcIsFat = srcTy.rfind("ptr<", 0) == 0 && srcTy.back() == '>'
                                         && ctx.interfaces.count(srcTy.substr(4, srcTy.size() - 5)) != 0;
                         if (srcIsFat) {
                             // already an owning fat pointer (moved in above) — store as is
                         } else if (pushVal != nullptr && !pushVal->getType()->isPointerTy()) {
                             // Source is a VALUE-MODEL local (struct). The list element is an owning fat
                             // pointer whose obj is freed by the elemKind-6 scope-drop — so it MUST point
                             // at HEAP, not the stack local (else the drop frees a stack address →
                             // "double free or corruption", test_list_of_iface_ptr). MOVE the model onto
                             // the heap (malloc + memcpy) and consume the source's own drop, so the list
                             // solely owns the object.
                             auto* const i8pT = ctx.builder.getInt8Ty()->getPointerTo();
                             llvm::Value* const stackAddr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
                                 srcSym->ir_alloca_inst != nullptr ? srcSym->ir_alloca_inst
                                                        : ctx.ir_gen->wrap(srcSym->alloca_inst)));
                             int64_t boxSz = 8;
                             auto sci = ctx.classes.find(srcSym->typeName);
                             if (sci != ctx.classes.end() && sci->second.type != nullptr) {
                                 llvm::DataLayout dl(ctx.module().getDataLayout());
                                 boxSz = static_cast<int64_t>(dl.getTypeAllocSize(sci->second.type));
                             }
                             llvm::Function* const mallocF = ctx.getFunction("malloc", i8pT, {ctx.getSizeType()});
                             llvm::Value* const heapBox = ctx.builder.CreateCall(mallocF, {ctx.getSizeConst(static_cast<uint64_t>(boxSz))}, "iface_box");
                             llvm::Function* const memcpyF = ctx.getFunction("memcpy", i8pT, {i8pT, i8pT, ctx.getSizeType()});
                             static_cast<void>(ctx.builder.CreateCall(memcpyF, {heapBox, stackAddr, ctx.getSizeConst(static_cast<uint64_t>(boxSz))}));
                             consumeLocalDrop(call->args[0].get());   // moved onto the heap — source must not free
                             pushVal = heapBox;
                             srcTy = "ptr<" + srcTy + ">";
                         } else {
                             // No other case.
                         }
                         llvm::Value* const fat = srcIsFat ? nullptr : buildInterfaceUpcast(pushVal, srcTy,
                                                                  llvm::cast<llvm::StructType>(llvmListElemType));
                         if (fat != nullptr) { pushVal = fat; }
                     }
                 } else {
                     // No other case.
                 }
             }
             // spec/61 §8 — the list OWNS an INDEPENDENT copy of every string element (dup at the
             // push site). This unifies (and subsumes) the older split paths — MOVE for owned
             // locals/interpolation temps and incref for borrowed member strings — into one robust
             // rule: pushing a plain local, a param, an interpolation temp, or a member/field access
             // (ent.player_id / <.name) all leave the source untouched, and the list's element
             // decref (kind-2 elemKind-1 drop) frees exactly this dup. Fixes uniformly both the
             // take_gone_players shared-buffer UAF (`malloc_consolidate: invalid chunk size`) and the
             // event_log dangling-temp corruption (a string pushed through a helper param, whose real
             // owner — the caller's interpolation temp — is freed at the caller's statement end).
             if (listElemName == "string" && pushVal != nullptr && pushVal->getType()->isPointerTy()) {
                 llvm::Type* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* const asP = pushVal->getType() == i8p ? pushVal : ctx.builder.CreateBitCast(pushVal, i8p);
                 llvm::Function* const dup = ctx.getFunction("aiml_str_dup", i8p, {i8p});
                 pushVal = ctx.builder.CreateCall(dup, { asP }, "list_str_own");
             }
             // A scalar of another width/kind is stored as the element type (an f32 literal pushed into a
             // list<f64> must occupy a double slot, not a float one).
             if (pushVal != nullptr && llvmListElemType != nullptr && pushVal->getType() != llvmListElemType) {
                 llvm::Type* const vt = pushVal->getType();
                 if (vt->isFloatingPointTy() && llvmListElemType->isFloatingPointTy()) {
                     pushVal = ctx.builder.CreateFPCast(pushVal, llvmListElemType, "push_fcast");
                 }
                 else if (vt->isIntegerTy() && llvmListElemType->isFloatingPointTy() && !vt->isIntegerTy(1)) {
                     pushVal = ctx.builder.CreateSIToFP(pushVal, llvmListElemType, "push_i2f");
                 }
                 else if (vt->isIntegerTy() && llvmListElemType->isIntegerTy()) {
                     pushVal = ctx.builder.CreateSExtOrTrunc(pushVal, llvmListElemType, "push_icast");
                 } else {
                     // no other case
                 }
             }
             ListImpl::push(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), pushVal);
             return nullptr;
         } else if (methodName == "pop") {
             // spec/71 §4: pop on an empty list raises IndexOutOfBoundsException ("index -1 of 0").
             {
                 llvm::Value* const lp = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                 ListImpl::checkIndex(ctx, lp, ctx.builder.CreateSub(ListImpl::getSize(ctx, lp), ctx.builder.getInt32(1)));
             }
             // spec/61 §5.4: a DISCARDED pop (`call: [l.pop]`, result unbound) must release the drained
             // element's owned heap — else the popped element leaks (the pop-loop idiom). Route owned-
             // element kinds to aiml_list_pop_free (frees last element, size--, keeps buffer).
             // A BOUND pop (decl/set) keeps the normal path so the binding owns/drops the result.
             const bool popDiscarded = ctx.popResultDiscarded;
             ctx.popResultDiscarded = false;   // consume: nested pops are not this discard
             if (popDiscarded && ctx.lifetimeDropsEnabled) {
                 int32_t ek = 0; int64_t esz = ctx.ptrStride(); llvm::GlobalVariable* sn = nullptr; int32_t snc = 0;
                 classifyListElem(listElemName, ek, esz, sn, snc);
                 if (ek != 0) {
                     auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                     llvm::Value* const pfListP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                     llvm::Value* const snArg = sn != nullptr ? static_cast<llvm::Value*>(sn)
                                             : llvm::ConstantPointerNull::get(i8p);
                     llvm::Function* const pf = ctx.getFunction("aiml_list_pop_free", ctx.builder.getVoidTy(),
                         {i8p, ctx.builder.getInt32Ty(), ctx.builder.getInt64Ty(), i8p, ctx.builder.getInt32Ty()});
                     static_cast<void>(ctx.builder.CreateCall(pf, { pfListP, ctx.builder.getInt32(ek),
                         ctx.builder.getInt64(esz), snArg, ctx.builder.getInt32(snc) }));
                     return nullptr;
                 }
             }
             llvm::Value* const popped = ListImpl::pop(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), llvmListElemType);
             // spec/61 §5.4/§8: pop transfers the slot's owning string ref → an owned temp (a binding
             // adopts it, a transient use is released at statement end).
             if (listElemName == "string" && popped != nullptr && popped->getType()->isPointerTy()
                 && ctx.lifetimeDropsEnabled && !ctx.stmtTempStack.empty()) {
                 aimlTrackStringTemp(ctx, popped);
             }
             return ctx.ir_gen->wrap(popped);
         } else if (methodName == "slice" && !argVals.empty()) {
             // spec/01/§5.4: list.slice(start, end) — shallow COPY of [start, end) into a fresh heap
             // handle (start inclusive, end exclusive; end optional → to len). Dash-free form of
             // `lst-a-b`. ListImpl::slice returns a real handle under memV3 (adopted by the caller).
             // spec/61 §5.1: a shallow copy of a MOVE-ONLY element (ptr<T>, a unique owner) would put
             // one owner into two containers → double free at drop (valgrind: Invalid free). Reject it;
             // use `{clone}` for a deep, independent copy.
             if (listElemName.rfind("ptr<", 0) == 0) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "list.slice of list<" + listElemName +
                     ">: the element type is move-only (a unique owner) — a shallow slice would "
                     "duplicate one owner into two containers (double free). Use {clone} (deep) "
                     "of the range instead (§5.1).");
                 return ctx.ir_gen->getInt32(0);
             }
             llvm::Type* const i32ty = ctx.builder.getInt32Ty();
             llvm::Value* const listP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
             llvm::Value* startV = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
             if (startV->getType()->isIntegerTy() && startV->getType()->getIntegerBitWidth() != 32) {
                 startV = ctx.builder.CreateIntCast(startV, i32ty, true, "slice_start");
             }
             llvm::Value* endV = (argVals.size() > 1)
                 ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]))
                 : ListImpl::getSize(ctx, listP);
             if (endV->getType()->isIntegerTy() && endV->getType()->getIntegerBitWidth() != 32) {
                 endV = ctx.builder.CreateIntCast(endV, i32ty, true, "slice_end");
             }
             // Element stride: nested-container / refcount-model elements are pointer-sized handles.
             llvm::Type* const sliceElemTy = (ctx.memV3 && (ctx.isMemV3ContainerHandle(listElemName)
                                                      || ctx.isRefcountModel(listElemName)))
                 ? llvm::PointerType::get(ctx.context, 0)
                 : llvmListElemType;
             // §5.4/§5.1: co-own each rc-bearing element (incref) so slice+source share with a
             // balanced refcount — scalars need none. ptr<T> was rejected above (move-only).
             const char* retainFn = nullptr;
             if (listElemName == "string")                       { retainFn = "aiml_str_incref"; }
             else if (ctx.isRefcountModel(listElemName))         { retainFn = "aiml_model_incref"; }
             else if (ctx.memV3 && (listElemName.rfind("list<", 0) == 0
                                    || listElemName.rfind("cascade<", 0) == 0)) { retainFn = "aiml_list_handle_incref"; }
             else if (ctx.memV3 && listElemName.rfind("map<", 0) == 0)          { retainFn = "aiml_map_handle_incref"; }
             else if (ctx.memV3 && (listElemName == "buffer"
                                    || listElemName.rfind("buffer<", 0) == 0))  { retainFn = "aiml_buffer_handle_incref"; } else {
                 // No other case.
             }
             llvm::Value* const sl = ListImpl::slice(ctx, listP, startV, endV, sliceElemTy, retainFn);
             // spec/61 §5.1: inline value-model elements were bit-copied → retain each member-wise.
             auto sci = ctx.classes.find(listElemName);
             if (sl != nullptr && retainFn == nullptr && sci != ctx.classes.end() && sci->second.hasHeapFields && sci->second.serNodesVar != nullptr
                 && sci->second.type != nullptr && !ctx.isRefcountModel(listElemName)) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 const uint64_t esz = ctx.module().getDataLayout().getTypeAllocSize(sci->second.type);
                 static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_list_retain_elems", ctx.builder.getVoidTy(),
                     {i8p, ctx.builder.getInt64Ty(), i8p, ctx.builder.getInt32Ty()}),
                     { sl, ctx.builder.getInt64(esz), sci->second.serNodesVar, ctx.builder.getInt32(sci->second.serNodesCount) }));
             }
             return ctx.ir_gen->wrap(sl);
         } else if (methodName == "get" && argVals.size() > 0) {
             ListImpl::checkIndex(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                                  static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])));   // spec/10
             // AIML v2 P3: a list<Model> element is a %M* — LOAD it (stride 8) and return the
             // reference. It is a pointer-to-struct, the same shape v1's getElementPtr yields for a
             // struct list, so downstream field access is identical. A borrow — the caller increfs
             // only if it BINDS the result into a local (visitDeclStmt's at/get share path).
             if (ctx.isRefcountModel(listElemName)) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 return ctx.ir_gen->wrap(ListImpl::get(ctx,
                     static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                     static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])), i8p));
             }
             // spec/61 §5.7 (memV3): a NESTED CONTAINER element is a HANDLE pointer stored at pointer
             // stride — load and return it (a borrow, matching visitAtExpr).  Without this the element
             // type is the inline %GenericList struct → the struct-stride getElementPtr branch below
             // GEPs by sizeof(struct) and returns garbage (test_mkp_math ability_score `.effects.get`).
             // Binding into a `list<T>` local increfs (emitListHandleDecl's at/get share path).
             if (ctx.memV3 && ctx.isMemV3ContainerHandle(listElemName)) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* const slot = ListImpl::getElementPtr(ctx,
                     static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                     static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])), i8p);
                 return ctx.ir_gen->wrap(ctx.builder.CreateLoad(i8p, slot, "list_get_innerh"));
             }
             // For struct element types, return a pointer (ptr<T>) instead of by-value copy
             if (llvmListElemType->isStructTy()) {
                 return ctx.ir_gen->wrap(ListImpl::getElementPtr(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])), llvmListElemType));
             }
             return ctx.ir_gen->wrap(ListImpl::get(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])), llvmListElemType));
         } else if (methodName == "insert" && argVals.size() > 1) {
             ListImpl::checkIndex(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                                  static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])), /*allowEnd=*/true);
             // spec/61 §4/§5.4/§5.7: insert acquires its own element reference exactly like push —
             // secured BEFORE the shift/realloc (source may live in this list).
             llvm::Value* insVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
             auto* const i8p = llvm::PointerType::get(ctx.context, 0);
             if (listElemName == "string" && insVal != nullptr && insVal->getType()->isPointerTy()) {
                 llvm::Value* const asP = insVal->getType() == i8p ? insVal : ctx.builder.CreateBitCast(insVal, i8p);
                 insVal = ctx.builder.CreateCall(ctx.getFunction("aiml_str_dup", i8p, {i8p}), { asP }, "list_ins_own");
             } else if (ctx.memV3 && ctx.isMemV3ContainerHandle(listElemName)) {
                 if (auto* const ve = dynamic_cast<VariableExpr*>(call->args[1].get()); ve != nullptr) {
                     if (ve->name.find('.') == std::string::npos && ve->name.find('<') == std::string::npos) {
                         if (Symbol* const s = resolveVariable(ve->name); s != nullptr) {
                             llvm::Value* const slot = (s->ir_alloca_inst != nullptr)
                                 ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(s->ir_alloca_inst)) : s->alloca_inst;
                             if (slot != nullptr) { insVal = ctx.builder.CreateLoad(i8p, slot, "ins_innerh"); }
                         }
                     }
                 }
                 const bool ptrIns = insVal != nullptr && insVal->getType()->isPointerTy();
                 if (ptrIns ? !isOwningContainerCall(call->args[1].get(), listElemName) : false) {
                     const char* const incF = (listElemName.rfind("map<", 0) == 0) ? "aiml_map_handle_incref"
                         : (listElemName == "buffer" || listElemName.rfind("buffer<", 0) == 0) ? "aiml_buffer_handle_incref"
                         : "aiml_list_handle_incref";
                     static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(incF, ctx.builder.getVoidTy(), {i8p}), { insVal }));
                 }
             } else if (ctx.isRefcountModel(listElemName) && insVal != nullptr && insVal->getType()->isPointerTy()) {
                 static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_model_incref", ctx.builder.getVoidTy(), {i8p}), { insVal }));
             } else if (insVal != nullptr && llvmListElemType != nullptr && insVal->getType() != llvmListElemType) {
                 // spec/01: a scalar of another width/kind takes the declared element type, exactly as
                 // `push` does — else ListImpl::insert derives the element stride from the value's own
                 // type (an i32 value into list<i64> → 4-byte slots, so reads see only the low 32 bits).
                 const llvm::Type* const vt = insVal->getType();
                 if (vt->isFloatingPointTy() && llvmListElemType->isFloatingPointTy()) {
                     insVal = ctx.builder.CreateFPCast(insVal, llvmListElemType, "ins_fcast");
                 } else if (vt->isIntegerTy() && llvmListElemType->isFloatingPointTy() && !vt->isIntegerTy(1)) {
                     insVal = ctx.builder.CreateSIToFP(insVal, llvmListElemType, "ins_i2f");
                 } else if (vt->isIntegerTy() && llvmListElemType->isIntegerTy()) {
                     insVal = ctx.builder.CreateSExtOrTrunc(insVal, llvmListElemType, "ins_icast");
                 } else {
                     // no other case
                 }
             } else {
                 // No other case.
             }
             ListImpl::insert(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])), insVal);
             return nullptr;
         } else if (methodName == "remove" && argVals.size() > 0) {
             ListImpl::checkIndex(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                                  static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])));   // spec/10
             // AIML v2 P3: a list<Model> stores %M* REFERENCES (stride 8, NOT the struct size). The
             // removed reference must be DECREF'd (balances push's incref) and the memmove must shift
             // by pointer stride — using the struct type here shifts by sizeof(Model) and corrupts the
             // pointer array (garbage element → aiml_model_incref SIGSEGV in the 9rooms buff remove).
             if (ctx.isRefcountModel(listElemName)) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* const listP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                 llvm::Value* const idxV  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                 // decref the element about to be removed (bounds already enforced by callers/at).
                 if (ctx.lifetimeDropsEnabled) {
                     // ctx.classes is keyed by the BARE class; a memV3 list<shared<T>> element name
                     // is "shared<T>" → strip the wrapper, else serNodes is not found and the removed
                     // element is never decref'd (probe 06: the shared model + its heap leaked).
                     std::string bareElem = listElemName;
                     if (bareElem.rfind("shared<", 0) == 0 && bareElem.back() == '>') {
                         bareElem = bareElem.substr(7, bareElem.size() - 8);
                     }
                     auto ci = ctx.classes.find(bareElem);
                     if (ci != ctx.classes.end() && ci->second.serNodesVar != nullptr) {
                         llvm::StructType* const lstTy = ListImpl::getListStructType(ctx);
                         llvm::Value* const dataP = ctx.builder.CreateLoad(i8p,
                             ctx.builder.CreateStructGEP(lstTy, listP, 2, "rm_dataPtr"), "rm_dataBase");
                         llvm::Value* const slot = ctx.builder.CreateInBoundsGEP(i8p, dataP, idxV, "rm_slot");
                         llvm::Value* const gone = ctx.builder.CreateLoad(i8p, slot, "rm_modelptr");
                         llvm::Function* const dref = ctx.getFunction("aiml_model_decref", ctx.builder.getVoidTy(),
                             {i8p, i8p, ctx.builder.getInt32Ty()});
                         static_cast<void>(ctx.builder.CreateCall(dref, { gone, ci->second.serNodesVar,
                                                        ctx.builder.getInt32(ci->second.serNodesCount) }));
                     }
                 }
                 // Shift with POINTER stride (i8p), and do NOT str-decref.
                 ListImpl::remove(ctx, listP, idxV, i8p, /*elemIsString=*/false);
                 return nullptr;
             }
             // spec/61 §5.5: list<ptr<Interface>> element = an owning fat pointer → release it via the
             // vtable free slot, shift by the fat-pointer stride.
             if (ctx.memV3 && listElemName.rfind("ptr<", 0) == 0 && listElemName.back() == '>'
                 && ctx.interfaces.count(listElemName.substr(4, listElemName.size() - 5)) != 0) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Type* const fatTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(listElemName)));
                 llvm::Value* const listP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                 llvm::Value* const idxV  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                 if (ctx.lifetimeDropsEnabled && fatTy != nullptr) {
                     llvm::StructType* const lstTy = ListImpl::getListStructType(ctx);
                     llvm::Value* const dataP = ctx.builder.CreateLoad(i8p,
                         ctx.builder.CreateStructGEP(lstTy, listP, 2, "rm_dataPtr"), "rm_dataBase");
                     llvm::Value* const slot = ctx.builder.CreateInBoundsGEP(fatTy, dataP, idxV, "rm_fatslot");
                     const int32_t mc = static_cast<int>(ctx.interfaces[listElemName.substr(4, listElemName.size() - 5)].methods.size());
                     static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_iface_elem_free", ctx.builder.getVoidTy(),
                         {i8p, ctx.builder.getInt32Ty()}), { slot, ctx.builder.getInt32(mc) }));
                 }
                 ListImpl::remove(ctx, listP, idxV, fatTy != nullptr ? fatTy : i8p, /*elemIsString=*/false);
                 return nullptr;
             }
             // spec/23 §5.5: a list<process> element is an owned handle → remove releases it.
             if (listElemName == "process") {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* const listP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                 llvm::Value* const idxV  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                 llvm::StructType* const lstTy = ListImpl::getListStructType(ctx);
                 llvm::Value* const dataP = ctx.builder.CreateLoad(i8p,
                     ctx.builder.CreateStructGEP(lstTy, listP, 2, "rm_dataPtr"), "rm_dataBase");
                 llvm::Value* const gone = ctx.builder.CreateLoad(i8p,
                     ctx.builder.CreateInBoundsGEP(i8p, dataP, idxV, "rm_slot"), "rm_proc");
                 static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_process_release", ctx.builder.getVoidTy(), {i8p}), { gone }));
                 ListImpl::remove(ctx, listP, idxV, i8p, /*elemIsString=*/false);
                 return nullptr;
             }
             // spec/61 §5.5 (memV3): list<ptr<T>> element = an OWNING box → remove RELEASES it
             // (deep-free fields + free shell) before the memmove shifts the pointer slots. Without
             // this the removed box + its heap leaked (probe 05). Pointer stride (i8p) for the shift.
             if (ctx.memV3 && listElemName.rfind("ptr<", 0) == 0 && listElemName.back() == '>') {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* const listP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                 llvm::Value* const idxV  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                 if (ctx.lifetimeDropsEnabled) {
                     std::string boxed = listElemName.substr(4, listElemName.size() - 5);
                     auto bi = ctx.classes.find(boxed);
                     llvm::StructType* const lstTy = ListImpl::getListStructType(ctx);
                     llvm::Value* const dataP = ctx.builder.CreateLoad(i8p,
                         ctx.builder.CreateStructGEP(lstTy, listP, 2, "rm_dataPtr"), "rm_dataBase");
                     llvm::Value* const slot = ctx.builder.CreateInBoundsGEP(i8p, dataP, idxV, "rm_slot");
                     llvm::Value* const gone = ctx.builder.CreateLoad(i8p, slot, "rm_ptrbox");
                     if (bi != ctx.classes.end() && bi->second.hasHeapFields && bi->second.serNodesVar != nullptr) {
                         llvm::Function* const dfree = ctx.getFunction("aiml_ser_free_decoded",
                             ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
                         static_cast<void>(ctx.builder.CreateCall(dfree, { gone, bi->second.serNodesVar,
                                                         ctx.builder.getInt32(bi->second.serNodesCount) }));
                     }
                     llvm::Function* const fr = ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p});
                     static_cast<void>(ctx.builder.CreateCall(fr, { gone }));
                 }
                 ListImpl::remove(ctx, listP, idxV, i8p, /*elemIsString=*/false);
                 return nullptr;
             }
             // spec/61 §5.7 (memV3): a NESTED CONTAINER element is a HANDLE → remove DECREFs it (via
             // its handle-rooted descriptor → recursive release at rc 0), then shifts pointer slots.
             if (ctx.memV3 && ctx.isMemV3ContainerHandle(listElemName)) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* const listP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                 llvm::Value* const idxV  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                 if (ctx.lifetimeDropsEnabled) {
                     int32_t nc = 0; llvm::GlobalVariable* const ed = elemHandleSerNodes(listElemName, nc);
                     if (ed != nullptr) {
                         llvm::StructType* const lstTy = ListImpl::getListStructType(ctx);
                         llvm::Value* const dataP = ctx.builder.CreateLoad(i8p,
                             ctx.builder.CreateStructGEP(lstTy, listP, 2, "rm_dataPtr"), "rm_dataBase");
                         llvm::Value* const slot = ctx.builder.CreateInBoundsGEP(i8p, dataP, idxV, "rm_slot");
                         llvm::Function* const dfree = ctx.getFunction("aiml_ser_free_decoded",
                             ctx.builder.getVoidTy(), {i8p, i8p, ctx.builder.getInt32Ty()});
                         static_cast<void>(ctx.builder.CreateCall(dfree, { slot, ed, ctx.builder.getInt32(nc) }));  // decref inner handle
                     }
                 }
                 ListImpl::remove(ctx, listP, idxV, i8p, /*elemIsString=*/false);
                 return nullptr;
             }
             // spec/61 §5.4: a VALUE-MODEL element (inline at struct stride) releases its members before
             // the shift (tests/lifetime/74). A value copy taken from it (CopyRetain) owns its refs.
             if (ctx.lifetimeDropsEnabled && llvmListElemType != nullptr && llvmListElemType->isStructTy()) {
                 int32_t ek = 0; int64_t esz = ctx.ptrStride(); llvm::GlobalVariable* sn = nullptr; int32_t snc = 0;
                 classifyListElem(listElemName, ek, esz, sn, snc);
                 if (ek == 2 && sn != nullptr) {
                     auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                     llvm::Value* const listP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                     llvm::Value* const idxV  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                     llvm::StructType* const lstTy = ListImpl::getListStructType(ctx);
                     llvm::Value* const dataP = ctx.builder.CreateLoad(i8p,
                         ctx.builder.CreateStructGEP(lstTy, listP, 2, "rm_dataPtr"), "rm_dataBase");
                     llvm::Value* const slot = ctx.builder.CreateInBoundsGEP(llvmListElemType, dataP, idxV, "rm_vslot");
                     static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_free_decoded", ctx.builder.getVoidTy(),
                         {i8p, i8p, ctx.builder.getInt32Ty()}), { slot, sn, ctx.builder.getInt32(snc) }));
                 }
             }
             ListImpl::remove(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0])), llvmListElemType, listElemName == "string");
             return nullptr;
         } else if (methodName == "clear") {
             llvm::Value* const clrListP = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
             // spec/61 §5.4: release each owned element's heap before resetting size — else clear()
             // silently leaks all elements (it only zeroed size). Every element kind releases here,
             // incl. elemKind 2 (value-model inline, tests/lifetime/73).
             if (ctx.lifetimeDropsEnabled) {
                 int32_t ek = 0; int64_t esz = ctx.ptrStride(); llvm::GlobalVariable* sn = nullptr; int32_t snc = 0;
                 classifyListElem(listElemName, ek, esz, sn, snc);
                 if (ek != 0) {
                     auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                     llvm::Value* const snArg = sn != nullptr ? static_cast<llvm::Value*>(sn)
                                             : llvm::ConstantPointerNull::get(i8p);
                     llvm::Function* const cf = ctx.getFunction("aiml_list_clear_elems", ctx.builder.getVoidTy(),
                         {i8p, ctx.builder.getInt32Ty(), ctx.builder.getInt64Ty(), i8p, ctx.builder.getInt32Ty()});
                     static_cast<void>(ctx.builder.CreateCall(cf, { clrListP, ctx.builder.getInt32(ek),
                         ctx.builder.getInt64(esz), snArg, ctx.builder.getInt32(snc) }));
                     return nullptr;   // size already reset by aiml_list_clear_elems
                 }
             }
             ListImpl::clear(ctx, clrListP);
             return nullptr;
         } else if (methodName == "free") {
             // Free the data array and reset the list to empty/null state
             llvm::Value* const listPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
             llvm::StructType* const lstTy = ListImpl::getListStructType(ctx);
             llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
             llvm::Value* const dataPtr = ctx.builder.CreateStructGEP(lstTy, listPtr, 2, "dataPtr");
             llvm::Value* const dataVal = ctx.builder.CreateLoad(i8p, dataPtr, "dataVal");
             llvm::Function* const freeFn = ctx.getFunction("free", ctx.builder.getVoidTy(), {i8p});
             static_cast<void>(ctx.builder.CreateCall(freeFn, {dataVal}));
             static_cast<void>(ctx.builder.CreateStore(llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)), dataPtr));
             static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), ctx.builder.CreateStructGEP(lstTy, listPtr, 0)));
             static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), ctx.builder.CreateStructGEP(lstTy, listPtr, 1)));
             return nullptr;
         } else if (methodName == "len") {
             return ctx.ir_gen->wrap(ListImpl::getSize(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca))));
         }
         // ── List-Builtins (spec/10_collections.md) ────────────────
         else if (methodName == "contains" || methodName == "index_of" ||
                  methodName == "count_of" || methodName == "remove_value") {
             // Value-lists only: struct/model elements have no canonical equality in M1.
             if (llvmListElemType != nullptr && llvmListElemType->isStructTy()) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "list<" + listElemName + ">." + methodName +
                     " is not supported for struct/model element types (no canonical equality in M1).");
                 return ctx.ir_gen->getInt32(0);
             }
             if (argVals.size() != 1) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "list<" + listElemName + ">." + methodName +
                     " expects 1 argument, got " + std::to_string(argVals.size()));
                 return ctx.ir_gen->getInt32(0);
             }
             llvm::Value* const listPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
             llvm::Value* const needle  = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
             if (methodName == "index_of") {
                 return ctx.ir_gen->wrap(ListImpl::indexOf(ctx, listPtr, needle, llvmListElemType, listElemName));
             }
             if (methodName == "count_of") {
                 return ctx.ir_gen->wrap(ListImpl::count(ctx, listPtr, needle, llvmListElemType, listElemName));
             }
             if (methodName == "contains") {
                 llvm::Value* const idx = ListImpl::indexOf(ctx, listPtr, needle, llvmListElemType, listElemName);
                 return ctx.ir_gen->wrap(ctx.builder.CreateZExt(
                     ctx.builder.CreateICmpSGE(idx, ctx.builder.getInt32(0)), ctx.builder.getInt32Ty()));
             }
             // remove_value: indexOf + conditional remove; returns i32 1 (removed) / 0.
             llvm::Value* const idx = ListImpl::indexOf(ctx, listPtr, needle, llvmListElemType, listElemName);
             llvm::Function* const pf = ctx.builder.GetInsertBlock()->getParent();
             llvm::Value* const outVar = ctx.createEntryAlloca(ctx.builder.getInt32Ty(), "lrmv_out");
             static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), outVar));
             auto* const rmBB  = llvm::BasicBlock::Create(ctx.context, "lrmv_do", pf);
             auto* const endBB = llvm::BasicBlock::Create(ctx.context, "lrmv_end", pf);
             static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateICmpSGE(idx, ctx.builder.getInt32(0)), rmBB, endBB));
             ctx.builder.SetInsertPoint(rmBB);
             ListImpl::remove(ctx, listPtr, idx, llvmListElemType, listElemName == "string");
             static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(1), outVar));
             static_cast<void>(ctx.builder.CreateBr(endBB));
             ctx.builder.SetInsertPoint(endBB);
             return ctx.ir_gen->wrap(ctx.builder.CreateLoad(ctx.builder.getInt32Ty(), outVar, "lrmv_res"));
         }
         else if (methodName == "extend") {
             if (argVals.size() != 1) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + className + ".extend expects 1 argument, got " +
                     std::to_string(argVals.size()));
                 return nullptr;
             }
             // The argument must be a list VARIABLE: we need its struct pointer
             // (alloca), not the by-value load that argVals[0] produced.  Also
             // static-type-check it against the receiver (no implicit conversion).
             llvm::Value* srcPtr = nullptr;
             std::string argTypeName;
             if (auto* const v = dynamic_cast<VariableExpr*>(call->args[0].get()); v != nullptr) {
                 if (Symbol* const s = resolveVariable(v->name); s != nullptr) {
                     argTypeName = s->typeName;
                     srcPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(
                         s->ir_alloca_inst != nullptr ? s->ir_alloca_inst
                                           : ctx.ir_gen->wrap(s->alloca_inst)));
                     // spec/61 §5 (memV3): the arg local's slot holds a POINTER to the handle; load it
                     // so extend reads the real {size,cap,data} struct, not the handle-pointer bytes
                     // (otherwise src looks empty → dst.len unchanged, test_list_builtins ext_len).
                     if (ctx.memV3 && srcPtr != nullptr && ctx.isMemV3ContainerHandle(s->typeName)) {
                         auto* const i8pH = llvm::PointerType::get(ctx.context, 0);
                         srcPtr = ctx.builder.CreateLoad(i8pH, srcPtr, "extend_src_h");
                     }
                 }
             }
             if (argTypeName.rfind("cascade<", 0) == 0 && !argTypeName.empty() && argTypeName.back() == '>') {
                 argTypeName = "list<i32>";
             }
             if (srcPtr == nullptr) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + className +
                     ".extend expects a list variable as argument.");
                 return nullptr;
             }
             if (!argTypeName.empty() && argTypeName != className) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + className + ".extend expects " + className +
                     ", got " + argTypeName);
                 return nullptr;
             }
             // spec/71 §5 (F71-2): the whole sequence must fit before the first element goes in.
             {
                 llvm::Value* dl = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                 ListImpl::checkCapacityLazy(ctx, dl, [&]() {
                     return ctx.builder.CreateAdd(ListImpl::getSize(ctx, dl), ListImpl::getSize(ctx, srcPtr), "cap_ext"); });
             }
             // Same co-ownership rule as slice (spec/61 §5.4): rc-bearing elements are
             // incref'd, an inline value model is retained member-wise via its ser nodes.
             const char* extRetainFn = nullptr;
             if (listElemName == "string")                       { extRetainFn = "aiml_str_incref"; }
             else if (ctx.isRefcountModel(listElemName))         { extRetainFn = "aiml_model_incref"; }
             else if (ctx.memV3 && (listElemName.rfind("list<", 0) == 0
                                    || listElemName.rfind("cascade<", 0) == 0)) { extRetainFn = "aiml_list_handle_incref"; }
             else if (ctx.memV3 && listElemName.rfind("map<", 0) == 0)          { extRetainFn = "aiml_map_handle_incref"; }
             else if (ctx.memV3 && (listElemName == "buffer"
                                    || listElemName.rfind("buffer<", 0) == 0))  { extRetainFn = "aiml_buffer_handle_incref"; } else {
                 // No other case.
             }
             llvm::Value* extSerNodes = nullptr;
             int32_t extSerCount = 0;
             if (extRetainFn == nullptr) {
                 auto eci = ctx.classes.find(listElemName);
                 if (eci != ctx.classes.end() && eci->second.hasHeapFields && eci->second.serNodesVar != nullptr
                     && eci->second.type != nullptr && !ctx.isRefcountModel(listElemName)) {
                     extSerNodes = eci->second.serNodesVar;
                     extSerCount = eci->second.serNodesCount;
                 }
             }
             ListImpl::extend(ctx,
                 static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                 srcPtr, llvmListElemType, extRetainFn, extSerNodes, extSerCount);
             return nullptr;
         }
         else if (methodName == "reverse" || methodName == "shuffle") {
             if (!argVals.empty()) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "list<" + listElemName + ">." + methodName +
                     " expects 0 arguments, got " + std::to_string(argVals.size()));
                 return nullptr;
             }
             llvm::Value* const listPtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
             if (methodName == "reverse") { ListImpl::reverse(ctx, listPtr, llvmListElemType); }
             else                          { ListImpl::shuffle(ctx, listPtr, llvmListElemType); }
             return nullptr;
         }
         else if (methodName == "join") {
             // spec/10 F10-21: list<string>.join(sep) → string
             if (listElemName != "string" || argVals.size() != 1) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "list<" + listElemName + ">.join: only list<string>.join(separator)");
                 return ctx.ir_gen->getInt32(0);
             }
             auto* const i8p = llvm::PointerType::get(ctx.context, 0);
             llvm::Value* const joined = ctx.builder.CreateCall(ctx.getFunction("aiml_list_join", i8p, {i8p, i8p}),
                 {static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]))}, "joined");
             if (ctx.lifetimeDropsEnabled && !ctx.stmtTempStack.empty()) { AIML::AST::aimlTrackStringTemp(ctx, joined); }
             return ctx.ir_gen->wrap(joined);
         }
         else if (methodName == "sort" || methodName == "sort_desc") {
             if (!argVals.empty()) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "list<" + listElemName + ">." + methodName +
                     " expects 0 arguments, got " + std::to_string(argVals.size()));
                 return nullptr;
             }
             const bool elemIsString = (listElemName == "string");
             const bool sortable = elemIsString || (llvmListElemType != nullptr &&
                 (llvmListElemType->isIntegerTy() || llvmListElemType->isFloatingPointTy()));
             if (!sortable) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "list<" + listElemName + ">." + methodName +
                     " supports only int, enum, float and string element types.");
                 return nullptr;
             }
             ListImpl::sortList(ctx,
                 static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)),
                 llvmListElemType, listElemName, methodName == "sort_desc");
             return nullptr;
         } else {
             // No other case.
         }
         // spec/10 §2: writing an element is a STATEMENT (`idx:`), not a method, and `idx:` is
         // only named in that section's header — so `list.set` sent people to remove/insert
         // instead.  Name the replacement here, and give the location while we are at it.
         {
             std::string hint;
             if (methodName == "set" || methodName == "put" || methodName == "replace") {
                 hint = " — write an element with `idx: [" + className + ", <index>, <value>]`"
                        " and read it with `{ at: [" + className + ", <index>] }` (spec/10 §2)";
             }
             else if (methodName == "get" || methodName == "at") {
                 hint = " — read an element with `{ at: [" + className + ", <index>] }` (spec/10 §2)";
             }
             else if (methodName == "size" || methodName == "length" || methodName == "count") {
                 hint = " — the length is the property `" + className + ".len` (spec/10 §1)";
             } else {
                 // no other case
             }
             LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Unknown list method: " + methodName +
                       " on " + className + hint);
         }
         return ctx.ir_gen->getInt32(0);
    }
    // Map Methods
    else if (className.find("map<") == 0) {
         // spec/10 F10-22: map<string:V>.keys() → list<string> (copies, byte order)
         if (methodName == "keys") {
             if (className.rfind("map<string:", 0) != 0 || !argVals.empty()) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + className + ".keys: only map<string:V>.keys()");
                 return ctx.ir_gen->getInt32(0);
             }
             auto* const i8p = llvm::PointerType::get(ctx.context, 0);
             llvm::Value* const out = ctx.memV3
                 ? static_cast<llvm::Value*>(ctx.builder.CreateCall(ctx.getFunction("aiml_list_handle_new", i8p, {}), {}, "keys_list"))
                 : static_cast<llvm::Value*>(ctx.createEntryAlloca(ListImpl::getListStructType(ctx), "keys_list"));
             ListImpl::initList(ctx, out, i8p, 8);
             static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_map_keys_fill", ctx.builder.getInt32Ty(), {i8p, i8p}),
                                    {static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), out}));
             return ctx.ir_gen->wrap(out);
         }
         llvm::StructType* mapStructTy = static_cast<llvm::StructType*>(ctx.ir_gen->unwrapType(baseElemTy));
         llvm::Type* vTy = nullptr;
         std::string vName;
         std::string inner = className.substr(4, className.length() - 5);
         const size_t colon = inner.find(':');
         if (colon != std::string::npos) {
             vName = inner.substr(colon + 1);
             vTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(vName)));
         }
         if (vTy == nullptr) { vTy = ctx.builder.getInt8Ty()->getPointerTo(); }
         // AIML v2 P3: a map<K:Model> stores %M* references (pointer values).
         const bool refVal = ctx.isRefcountModel(vName);
         if (refVal) { vTy = ctx.builder.getInt8Ty()->getPointerTo(); }
         // spec/61 §5.7: nested container values are handle slots (same classification as the decl).
         const bool handleVal = ctx.memV3 && ctx.isMemV3ContainerHandle(vName);
         if (handleVal) { vTy = ctx.builder.getInt8Ty()->getPointerTo(); }
         // spec/61 §5.4/§5.5/§5.7: how a stored value is released on replace/remove.
         llvm::GlobalVariable* relDesc = nullptr; int32_t relN = 0; int32_t relKind = 0;
         bool inlineModelVal = false;
         {
             auto ci = ctx.classes.find(vName);
             inlineModelVal = !refVal && !handleVal && ci != ctx.classes.end() && ci->second.hasHeapFields
                 && ci->second.serNodesVar != nullptr && ci->second.type != nullptr;
         }
         if (ctx.lifetimeDropsEnabled) {
             if (handleVal) { relDesc = elemHandleSerNodes(vName, relN); relKind = relDesc != nullptr ? 1 : 0; }
             else if (refVal) {
                 std::string bare = vName;
                 if (bare.rfind("shared<", 0) == 0 && bare.back() == '>') { bare = bare.substr(7, bare.size() - 8); }
                 auto ci = ctx.classes.find(bare);
                 if (ci != ctx.classes.end() && ci->second.serNodesVar != nullptr) {
                     relDesc = ci->second.serNodesVar; relN = ci->second.serNodesCount; relKind = 2;
                 }
             } else if (vName.rfind("ptr<", 0) == 0 && vName.back() == '>'
                        && ctx.interfaces.count(vName.substr(4, vName.size() - 5)) != 0) {
                 relKind = 6;   // owning interface fat pointer → vtable free slot
                 relN = static_cast<int>(ctx.interfaces[vName.substr(4, vName.size() - 5)].methods.size());
             } else if (vName.rfind("ptr<", 0) == 0 && vName.back() == '>') {
                 std::string boxed = vName.substr(4, vName.size() - 5);
                 auto bci = ctx.classes.find(boxed);
                 if (bci != ctx.classes.end() && bci->second.type != nullptr && ctx.classGroupContainers.count(boxed) == 0
                     && ctx.cascadeClasses.count(boxed) == 0) {
                     relKind = 3;
                     if (bci->second.hasHeapFields && bci->second.serNodesVar != nullptr) { relDesc = bci->second.serNodesVar; relN = bci->second.serNodesCount; }
                 }
             } else {
                 auto ci = ctx.classes.find(vName);
                 if (ci != ctx.classes.end() && ci->second.hasHeapFields && ci->second.serNodesVar != nullptr && ci->second.type != nullptr) {
                     relDesc = ci->second.serNodesVar; relN = ci->second.serNodesCount; relKind = 1;
                 }
             }
         }
         if (methodName == "set" && argVals.size() > 1) {
             llvm::Value* keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
             llvm::Value* valVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
             if (handleVal) {
                 // The handle of a container local lives in its slot (the expression value is the struct).
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 if (auto* const ve = dynamic_cast<VariableExpr*>(call->args[1].get()); ve != nullptr) {
                     if (ve->name.find('.') == std::string::npos && ve->name.find('<') == std::string::npos) {
                         if (Symbol* const s = resolveVariable(ve->name); s != nullptr) {
                             llvm::Value* const slot = (s->ir_alloca_inst != nullptr)
                                 ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(s->ir_alloca_inst)) : s->alloca_inst;
                             if (slot != nullptr) { valVal = ctx.builder.CreateLoad(i8p, slot, "put_valh"); }
                         }
                     }
                 }
                 if (valVal == nullptr || !valVal->getType()->isPointerTy()) {
                     LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "map<" + inner + ">.put: container value is not a handle (spec/61 §5.7)");
                     return nullptr;
                 }
             }
             const bool valIsString = (vName == "string");
             // AIML v2 P3: refcount-model value → incref + store the %M* (share). The map OWNS a
             // reference (balanced by the map-free valKind-3 decref); the source keeps its own.
             if (refVal) {
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* const objp = (valVal->getType() == i8p) ? valVal
                                     : ctx.builder.CreateBitCast(valVal, i8p, "put_modelptr");
                 llvm::Function* const inc = ctx.getFunction("aiml_model_incref", ctx.builder.getVoidTy(), {i8p});
                 static_cast<void>(ctx.builder.CreateCall(inc, { objp }));
                 if (keyVal->getType()->isPointerTy() && keyVal->getType() != i8p) {
                     keyVal = ctx.builder.CreateBitCast(keyVal, i8p);
                 }
                 MapImpl::put(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), keyVal, objp, mapStructTy, false,
                              relDesc, relN, relKind);
                 return nullptr;
             }
             // spec/61 §8: MapImpl::put now DUPS string keys and string values (map owns its own
             // copy), so the caller is a pure BORROWER — its key/value temp or declared local
             // keeps its normal scope-drop and frees itself, no matter how many call frames away
             // it was declared (fixes the ManaPool.add_color→colors.put helper-indirection where
             // caller-side drop-suppression could not reach the real owner one frame up → the key
             // was freed under the map → all mana colors collapsed into one slot).
             // NON-string values (model/ptr) still MOVE into the map (stored raw): suppress the
             // caller's drop for those, exactly as before.
             bool deepCopyModel = false;
             if (inlineModelVal) {
                 // spec/61 §5.4/§7: a named local with its own drop MOVES in, an owning call is adopted,
                 // anything else (member / at / get view) is deep-copied so the map owns an independent value.
                 Expr* const src = call->args[1].get();
                 bool moveLocal = false;
                 if (auto* const ve = dynamic_cast<VariableExpr*>(src); ve != nullptr) {
                     if (ve->name.find('.') == std::string::npos && ve->name.find('<') == std::string::npos) {
                         if (Symbol* const s = resolveVariable(ve->name); s != nullptr) {
                             llvm::Value* const a = (s->ir_alloca_inst != nullptr)
                                 ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(s->ir_alloca_inst)) : s->alloca_inst;
                             // same rule as push: only a drop in the innermost frame dominates the scope exit;
                             // a put inside a nested/conditional block deep-copies (the source keeps its drop).
                             if (a != nullptr && !ctx.cleanupStack.empty()) {
                                 for (auto& d : ctx.cleanupStack.back()) { if (d.addr == a && d.kind == 0) { moveLocal = true; } }
                             }
                         }
                     }
                 }
                 const bool adoptCall = isOwningContainerCall(src, vName);
                 deepCopyModel = !moveLocal && !adoptCall;
                 if (moveLocal) { consumeLocalDrop(src); }
             } else if (!valIsString && !handleVal) {
                 consumeStringTemp(valVal);
                 if (call->args.size() > 1) { consumeLocalDrop(call->args[1].get()); }
             } else {
                 // No other case.
             }
             if (deepCopyModel && valVal != nullptr) {
                 auto ci = ctx.classes.find(vName);
                 llvm::Type* const mt = ci->second.type;
                 auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                 llvm::Value* srcAddr = valVal;
                 if (!valVal->getType()->isPointerTy()) {
                     srcAddr = ctx.createEntryAlloca(valVal->getType(), "put_src");
                     static_cast<void>(ctx.builder.CreateStore(valVal, srcAddr));
                 }
                 llvm::Value* const tmp = ctx.createEntryAlloca(mt, "put_copy");
                 static_cast<void>(ctx.builder.CreateStore(llvm::ConstantAggregateZero::get(mt), tmp));
                 static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_ser_deep_copy", ctx.builder.getVoidTy(),
                     {i8p, i8p, i8p, ctx.builder.getInt32Ty()}),
                     { tmp, srcAddr, ci->second.serNodesVar, ctx.builder.getInt32(ci->second.serNodesCount) }));
                 valVal = ctx.builder.CreateLoad(mt, tmp, "put_copy_val");
             } else if (inlineModelVal && valVal != nullptr && valVal->getType()->isPointerTy()) {
                 valVal = ctx.builder.CreateLoad(ctx.classes.find(vName)->second.type, valVal, "put_val");
             } else {
                 // No other case.
             }
             // Interface upcast for put(key, ptr<Concrete>) when V = ptr<Interface>.
             // Centralised in Compiler::buildInterfaceUpcast.
             if (vTy->isStructTy() && llvm::cast<llvm::StructType>(vTy)->hasName() &&
                 llvm::cast<llvm::StructType>(vTy)->getName().starts_with("AimlFatPtr_")) {
                 // a variable, a member or a fresh `{ new: Concrete }` (declaredTypeOfExpr)
                 const std::string srcTy = declaredTypeOfExpr(call->args[1].get());
                 if (!srcTy.empty()) {
                     llvm::Value* const fat = buildInterfaceUpcast(valVal, srcTy, llvm::cast<llvm::StructType>(vTy));
                     if (fat != nullptr) { valVal = fat; }
                 }
             }
             if (vTy->isPointerTy() && valVal->getType()->isStructTy()) {
                 if (const auto varExpr = dynamic_cast<VariableExpr*>(call->args[1].get()); varExpr != nullptr) {
                     Symbol* const s = resolveVariable(varExpr->name);
                     if (s != nullptr) { valVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(s->ir_alloca_inst != nullptr ? s->ir_alloca_inst : ctx.ir_gen->wrap(s->alloca_inst))); }
                 }
             }
             if (vTy->isPointerTy() && valVal->getType()->isPointerTy() && valVal->getType() != vTy) {
                 valVal = ctx.builder.CreateBitCast(valVal, vTy);
             }
             if (keyVal->getType()->isPointerTy() && keyVal->getType() != ctx.builder.getInt8Ty()->getPointerTo()) {
                 keyVal = ctx.builder.CreateBitCast(keyVal, ctx.builder.getInt8Ty()->getPointerTo());
             }
             if (ctx.memV3 && ctx.lifetimeDropsEnabled && ctx.isMemV3ContainerHandle(vName)) {
                 // spec/61 §5.7: a copy source (member / at / accessor) is co-owned → incref.
                 Expr* const src = call->args[1].get();
                 auto* const sv = dynamic_cast<VariableExpr*>(src);
                 // spec/61 §5.7: any named/viewed source (local, member, at, accessor) is co-owned → incref;
                 // only an owning call result moves in.
                 (void)sv;
                 const bool copySrc = !isOwningContainerCall(src, vName);
                 if (copySrc && valVal->getType()->isPointerTy()) {
                     const char* const incF = (vName.rfind("map<", 0) == 0) ? "aiml_map_handle_incref"
                         : (vName == "buffer" || vName.rfind("buffer<", 0) == 0) ? "aiml_buffer_handle_incref"
                         : "aiml_list_handle_incref";
                     auto* const i8p = llvm::PointerType::get(ctx.context, 0);
                     static_cast<void>(ctx.builder.CreateCall(ctx.getFunction(incF, ctx.builder.getVoidTy(), {i8p}), { valVal }));
                 }
             }
             // spec/01: widen/narrow a scalar value to the map's DECLARED value type before the
             // store. MapImpl::put derives the value-array stride from valVal's own type (opaque
             // pointers hide the declared type in the map struct), so an i32 value into a
             // map<string:i64> would make 4-byte value slots while `.get` reads 8 — storing only
             // the low 32 bits. Mirrors the map-literal path in visitDeclStmt.
             if (valVal != nullptr && vTy->isIntegerTy() && valVal->getType()->isIntegerTy()
                 && valVal->getType() != vTy) {
                 valVal = ctx.builder.CreateZExtOrTrunc(valVal, vTy, "map_set_vw");
             } else if (valVal != nullptr && vTy->isFloatingPointTy() && valVal->getType()->isFloatingPointTy()
                 && valVal->getType() != vTy) {
                 valVal = ctx.builder.CreateFPCast(valVal, vTy, "map_set_vw");
             } else {
                 // Already the declared type, or not a scalar: stored as it is.
             }
             {   // spec/71 F71-2: a NEW key past .capacity is refused; overwriting a key is free.
                 llvm::Value* mp = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                 ListImpl::checkCapacityLazy(ctx, mp, [&]() {
                     llvm::Value* has = ctx.builder.CreateZExt(MapImpl::contains(ctx, mp, keyVal, mapStructTy),
                                                               ctx.builder.getInt32Ty(), "map_cap_has");
                     return ctx.builder.CreateAdd(MapImpl::getSize(ctx, mp, mapStructTy),
                                                  ctx.builder.CreateSub(ctx.builder.getInt32(1), has), "map_cap_next");
                 });
             }
             MapImpl::put(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), keyVal, valVal, mapStructTy, valIsString,
                          relDesc, relN, relKind);
             return nullptr;
         } else if ((methodName == "get" || methodName == "get_copy") && argVals.size() > 0) {
             // spec/61 §5.4: get_copy returns an independent copy of the value. For a value/scalar
             // value type it is identical to get (get already yields a value copy); for a handle
             // value type a deep-copy refinement is future work — accepted alias for now.
             llvm::Value* keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
             if (keyVal->getType()->isPointerTy() && keyVal->getType() != ctx.builder.getInt8Ty()->getPointerTo()) {
                 keyVal = ctx.builder.CreateBitCast(keyVal, ctx.builder.getInt8Ty()->getPointerTo());
             }
             // spec/61 §5.4: binding an inline value-model slot as ref<V>/ptr<V> borrows the slot itself.
             const std::string& tgt = ctx.deserializeTargetType;
             const bool slotView = inlineModelVal && methodName == "get"
                 && (tgt == "ref<" + vName + ">" || tgt == "ptr<" + vName + ">");
             llvm::Value* const mp = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
             llvm::Value* const got = MapImpl::get(ctx, mp, keyVal, vTy, mapStructTy, slotView);
             if (argVals.size() == 1) { return ctx.ir_gen->wrap(got); }
             // spec/71 §3: get(k, d) — d when k is missing.  For scalar, enum and string values:
             // a handle value (container, model) would mix an owned result with a borrowed default.
             if (argVals.size() > 2 || !(vTy->isIntegerTy() || vTy->isFloatingPointTy() || vName == "string")) {
                 LOG_ERROR(ctx.fmtLoc(call->sourceNode) + className + "." + methodName +
                           (argVals.size() > 2 ? " expects get(k) or get(k, default)"
                                               : "(k, default): a default exists for scalar, enum and string values; "
                                                 "a missing " + vName + " is null — ask has(k) (spec/71 §3)"));
                 return ctx.ir_gen->getInt32(0);
             }
             llvm::Value* dflt = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
             if (dflt->getType() != got->getType()) {
                 if (got->getType()->isPointerTy()) { dflt = ctx.builder.CreateBitCast(dflt, got->getType()); }
                 else if (got->getType()->isFloatingPointTy()) {
                     dflt = dflt->getType()->isFloatingPointTy() ? ctx.builder.CreateFPCast(dflt, got->getType())
                                                                 : ctx.builder.CreateSIToFP(dflt, got->getType());
                 }
                 else if (dflt->getType()->isIntegerTy()) { dflt = ctx.builder.CreateSExtOrTrunc(dflt, got->getType()); } else { /* no other case */ }
             }
             return ctx.ir_gen->wrap(ctx.builder.CreateSelect(MapImpl::contains(ctx, mp, keyVal, mapStructTy),
                                                              got, dflt, "map_get_or"));
         } else if (methodName == "clear") {
             // spec/10: empties the map.  The key type is only in the type name (the
             // remove variant gets it via its argument), so derive it here.
             std::string kName = (colon == std::string::npos) ? inner : inner.substr(0, colon);
             llvm::Type* kTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(kName)));
             if (kTy == nullptr || kName == "string") { kTy = ctx.builder.getInt8Ty()->getPointerTo(); }
             MapImpl::clear(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), kTy, vTy,
                            mapStructTy, kName == "string", vName == "string",
                            relDesc, relN, relKind);
             return nullptr;
         } else if (methodName == "delete" && argVals.size() > 0) {
             llvm::Value* keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
             if (keyVal->getType()->isPointerTy() && keyVal->getType() != ctx.builder.getInt8Ty()->getPointerTo()) {
                 keyVal = ctx.builder.CreateBitCast(keyVal, ctx.builder.getInt8Ty()->getPointerTo());
             }
             // spec/71 §1.2: delete(k) → 1 if k was there, else 0.
             llvm::Value* const mp = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
             llvm::Value* const had = ctx.builder.CreateZExt(MapImpl::contains(ctx, mp, keyVal, mapStructTy),
                                                       ctx.builder.getInt32Ty(), "map_had");
             MapImpl::remove(ctx, mp, keyVal, vTy, mapStructTy, vName == "string", relDesc, relN, relKind);
             return ctx.ir_gen->wrap(had);
         } else if (methodName == "has" && argVals.size() > 0) {
             llvm::Value* keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
             if (keyVal->getType()->isPointerTy() && keyVal->getType() != ctx.builder.getInt8Ty()->getPointerTo()) {
                 keyVal = ctx.builder.CreateBitCast(keyVal, ctx.builder.getInt8Ty()->getPointerTo());
             }
             llvm::Value* const res1 = MapImpl::contains(ctx, static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), keyVal, mapStructTy);
             llvm::Value* const res32 = ctx.builder.CreateZExt(res1, ctx.builder.getInt32Ty(), "contains_i32");
             return ctx.ir_gen->wrap(res32);
         } else {
             // No other case.
         }
         LOG_ERROR(ctx.fmtLoc() + "Unknown map method: " + methodName + " on " + className
                   + " (set, get, get_copy, has, delete, keys, clear; .len, .empty, .capacity are properties)");
         return ctx.ir_gen->getInt32(0);
    }
    // hashmap<K:V> methods (spec/69): put/get/add/contains/remove/len/clear/keys
    else if (HashmapImpl::isHashmapType(className)) {
        std::vector<llvm::Value*> raw;
        for (auto* a : argVals) { raw.push_back(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(a))); }
        bool known = true;
        llvm::Value* const res = HashmapImpl::method(ctx, className,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), methodName, raw, known);
        if (!known) { return ctx.ir_gen->getInt32(0); }
        return res != nullptr ? ctx.ir_gen->wrap(res) : nullptr;
    }
    // Channel Methods: chan<T>.send / chan<T>.recv / chan<T>.init
    else if (className.rfind("chan<", 0) == 0 && className.back() == '>') {
        std::string elemName = className.substr(5, className.length() - 6); // skip "chan<", drop ">"
        llvm::Type* elemTy = static_cast<llvm::Type*>(
            ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(elemName)));
        if (elemTy == nullptr) { elemTy = ctx.builder.getInt64Ty(); }

        llvm::Value* const rawAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));

        if ((methodName == "send" || methodName == "send_unique") && !argVals.empty()) {
            // spec/61 §5.3: send moves an exclusive value across the thread boundary.
            // send_unique is the runtime-checked escape (rc==1 assertion) — accepted here as the
            // same move; the exclusivity assertion is a future runtime-check refinement.
            llvm::Value* const val = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            ChanImpl::send(ctx, rawAlloca, val, elemTy);
            return nullptr;
        } else if (methodName == "recv") {
            return ctx.ir_gen->wrap(ChanImpl::recv(ctx, rawAlloca, elemTy));
        } else if (methodName == "init") {
            llvm::Value* cap = argVals.empty()
                ? ctx.builder.getInt64(1)
                : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            if (cap->getType()->isIntegerTy(32)) {
                cap = ctx.builder.CreateZExt(cap, ctx.builder.getInt64Ty(), "cap_i64");
            }
            if (ctx.memV3 && ctx.lifetimeDropsEnabled) {   // spec/61 Class 5: re-init releases the old channel
                auto* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_chan_release", ctx.builder.getVoidTy(), {i8p}),
                    { ctx.builder.CreateLoad(i8p, rawAlloca, "chan_old") }));
            }
            ChanImpl::init(ctx, rawAlloca, cap);
            return nullptr;
        } else {
            // No other case.
        }
        LOG_ERROR(ctx.fmtLoc() + "Unknown channel method: " + methodName);
        return ctx.ir_gen->getInt32(0);
    }
    // ── Store<T> methods ─────────────────────────────────────────────────────
    else if (className.rfind("Store<", 0) == 0 && className.back() == '>') {
        std::string elemName = className.substr(6, className.size() - 7);
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        llvm::Type* const i64 = ctx.builder.getInt64Ty();
        llvm::Value* const storePtr = ctx.builder.CreateLoad(i8p,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), "store_ptr");

        if (methodName == "add" && !call->args.empty()) {
            // Need raw address of entity element, not loaded value
            llvm::Value* elemPtr = nullptr;
            if (auto* const varE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); varE != nullptr) {
                Symbol* const varSym = resolveVariable(varE->name);
                if (varSym != nullptr) {
                    llvm::Value* const allocaV = (varSym->alloca_inst != nullptr)
                        ? static_cast<llvm::Value*>(varSym->alloca_inst)
                        : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(varSym->ir_alloca_inst));
                    elemPtr = ctx.builder.CreateBitCast(allocaV, i8p);
                }
            }
            if (elemPtr == nullptr && !argVals.empty()) {
                llvm::Value* const v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                if (v->getType()->isPointerTy()) {
                    elemPtr = ctx.builder.CreateBitCast(v, i8p);
                } else {
                    llvm::AllocaInst* const tmp = ctx.createEntryAlloca(v->getType(), "ins_tmp");
                    static_cast<void>(ctx.builder.CreateStore(v, tmp));
                    elemPtr = ctx.builder.CreateBitCast(tmp, i8p);
                }
            }
            if (elemPtr == nullptr) { return ctx.ir_gen->getInt32(-1); }

            int64_t elemSize = ctx.ptrStride();   // spec/61 §5.7
            if (ctx.classes.count(elemName) != 0 && ctx.classes[elemName].type != nullptr) {
                llvm::DataLayout dl(ctx.module().getDataLayout());
                elemSize = static_cast<int64_t>(dl.getTypeAllocSize(ctx.classes[elemName].type));
            } else if (ctx.classes.count(elemName) != 0 && ctx.classes[elemName].packed_size > 0) {
                elemSize = static_cast<int64_t>(ctx.classes[elemName].packed_size);
            } else {
                // No other case.
            }
            llvm::Function* const f = ctx.getFunction("aiml_db_store_insert", i32, {i8p, i8p, i64});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {storePtr, elemPtr,
                ctx.builder.getInt64(elemSize)}));

        } else if (methodName == "update" && call->args.size() >= 2) {
            // args: [id (i32), elem (struct)] — id already in argVals[0], elem needs alloca
            llvm::Value* const idVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* elemPtr = nullptr;
            if (auto* const varE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[1].get()); varE != nullptr) {
                Symbol* const varSym = resolveVariable(varE->name);
                if (varSym != nullptr) {
                    llvm::Value* const allocaV = (varSym->alloca_inst != nullptr)
                        ? static_cast<llvm::Value*>(varSym->alloca_inst)
                        : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(varSym->ir_alloca_inst));
                    elemPtr = ctx.builder.CreateBitCast(allocaV, i8p);
                }
            }
            if (elemPtr == nullptr && argVals.size() >= 2) {
                llvm::Value* const v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
                if (v->getType()->isPointerTy()) {
                    elemPtr = ctx.builder.CreateBitCast(v, i8p);
                } else {
                    llvm::AllocaInst* const tmp = ctx.createEntryAlloca(v->getType(), "upd_tmp");
                    static_cast<void>(ctx.builder.CreateStore(v, tmp));
                    elemPtr = ctx.builder.CreateBitCast(tmp, i8p);
                }
            }
            if (elemPtr == nullptr) { return ctx.ir_gen->getInt32(-1); }

            int64_t elemSize = ctx.ptrStride();   // spec/61 §5.7
            if (ctx.classes.count(elemName) != 0 && ctx.classes[elemName].type != nullptr) {
                llvm::DataLayout dl(ctx.module().getDataLayout());
                elemSize = static_cast<int64_t>(dl.getTypeAllocSize(ctx.classes[elemName].type));
            } else if (ctx.classes.count(elemName) != 0 && ctx.classes[elemName].packed_size > 0) {
                elemSize = static_cast<int64_t>(ctx.classes[elemName].packed_size);
            } else {
                // No other case.
            }
            llvm::Function* const f = ctx.getFunction("aiml_db_store_update", i32, {i8p, i32, i8p, i64});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f,
                {storePtr, idVal, elemPtr, ctx.builder.getInt64(elemSize)}));

        } else if (methodName == "get" && !argVals.empty()) {
            llvm::Value* const idVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Function* const f = ctx.getFunction("aiml_db_store_get", i8p, {i8p, i32});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {storePtr, idVal}));

        } else if (methodName == "get_by_key" && !argVals.empty()) {
            if (ctx.classes.count(elemName) == 0 || ctx.classes[elemName].primaryKey.empty() ||
                ctx.classes[elemName].members.count(ctx.classes[elemName].primaryKey) == 0) {
                LOG_ERROR(ctx.fmtLoc() + "get_by_key: no primary_key defined for " + elemName);
                return ctx.ir_gen->getInt32(0);
            }
            auto& ci       = ctx.classes[elemName];
            auto& pkMember = ci.members[ci.primaryKey];
            int32_t keyOffset = 0;
            int32_t keySize = 0;
            if (ci.type != nullptr) {
                llvm::DataLayout dl(ctx.module().getDataLayout());
                auto* const sl  = dl.getStructLayout(llvm::cast<llvm::StructType>(ci.type));
                keyOffset = static_cast<int32_t>(sl->getElementOffset(static_cast<unsigned>(pkMember.index)));
                keySize   = static_cast<int32_t>(dl.getTypeAllocSize(pkMember.type));
            }
            const int32_t isStr = (pkMember.typeName == "string") ? 1 : 0;

            llvm::Value* const keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* keyPtr = nullptr;
            if (keyVal->getType()->isPointerTy()) {
                keyPtr = keyVal;
            } else {
                llvm::AllocaInst* const tmp = ctx.createEntryAlloca(
                    keyVal->getType(), "pk_tmp");
                static_cast<void>(ctx.builder.CreateStore(keyVal, tmp));
                keyPtr = ctx.builder.CreateBitCast(tmp, i8p);
            }
            llvm::Function* const f = ctx.getFunction("aiml_db_store_get_by_key",
                i8p, {i8p, i8p, i32, i32, i32});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {
                storePtr, keyPtr,
                ctx.builder.getInt32(keyOffset),
                ctx.builder.getInt32(keySize),
                ctx.builder.getInt32(isStr)
            }));

        } else if (methodName == "delete" && !argVals.empty()) {
            llvm::Value* const idVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            // spec/71 §1.4: delete(id) → 1 if the row was there, else 0.
            llvm::Function* const f = ctx.getFunction("aiml_db_store_delete", i32, {i8p, i32});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {storePtr, idVal}, "store_had"));

        } else if (methodName == "len") {
            llvm::Function* const f = ctx.getFunction("aiml_db_store_len", i32, {i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {storePtr}));
        } else {
            // No other case.
        }
        LOG_ERROR(ctx.fmtLoc() + "Unknown Store method: " + methodName);
        return ctx.ir_gen->getInt32(0);
    }
    // ── Kv<K:V> methods ──────────────────────────────────────────────────────
    else if (className.rfind("Kv<", 0) == 0 && className.back() == '>') {
        std::string inner = className.substr(3, className.size() - 4);
        const size_t colon = inner.find(':');
        std::string vName = (colon != std::string::npos) ? inner.substr(colon + 1) : "string";

        int64_t valSize = 0;
        if      (vName == "string") { valSize = 0; }
        else if (vName == "i32")    { valSize = 4; }
        else if (vName == "i64")    { valSize = 8; }
        else if (vName == "f32")    { valSize = 4; }
        else if (vName == "f64")    { valSize = 8; }
        else if (ctx.classes.count(vName) != 0 && ctx.classes[vName].type != nullptr) {
            llvm::DataLayout dl(ctx.module().getDataLayout());
            valSize = static_cast<int64_t>(dl.getTypeAllocSize(ctx.classes[vName].type));
        } else {
            // No other case.
        }

        llvm::Type* i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* i32 = ctx.builder.getInt32Ty();
        llvm::Type* i64 = ctx.builder.getInt64Ty();
        llvm::Value* kvPtr = ctx.builder.CreateLoad(i8p,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), "kv_ptr");

        if (methodName == "set" && argVals.size() >= 2) {
            llvm::Value* keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* const valVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
            // spec/71 F71-2: a NEW key past .capacity is refused; overwriting a key is free.
            ListImpl::checkCapacityLazy(ctx, kvPtr, [&]() {
                llvm::Value* has = ctx.builder.CreateCall(ctx.getFunction("aiml_db_kv_has", i32, {i8p, i8p}),
                                                          {kvPtr, keyVal}, "kv_cap_has");
                llvm::Value* len = ctx.builder.CreateCall(ctx.getFunction("aiml_db_kv_len", i32, {i8p}), {kvPtr}, "kv_cap_len");
                return ctx.builder.CreateAdd(len, ctx.builder.CreateSub(ctx.builder.getInt32(1), has), "kv_cap_next");
            });
            llvm::Value* valPtr = nullptr;
            if (valSize == 0) {
                valPtr = valVal; // string: pass char* directly
            } else if (valVal->getType()->isPointerTy()) {
                // ptr<T> arg (e.g. p = kv.get(k) declared as ptr<Player>): valVal
                // is already a pointer to the struct. Pass it through — no temp
                // alloca needed. This enables the "view/sync" pattern where the
                // user mutates a kv entry in place and writes it back under the
                // same key (cache stays canonical because mutations went directly
                // through the pointer; encode reads up-to-date state).
                valPtr = ctx.builder.CreateBitCast(valVal, i8p);
            } else {
                // Value-type arg (loaded struct): spill into a temp alloca so
                // we can pass a pointer.
                // spec/01: a scalar value narrower than the DECLARED value type is widened to it
                // first, so the spill (and the valSize-byte copy into the store) carries all the
                // bits — an i32 into a kv<...:i64> would otherwise spill 4 bytes and the i64 read
                // back only the low 32.
                llvm::Value* spillVal = valVal;
                llvm::Type* const declVTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(vName)));
                if (declVTy != nullptr && spillVal->getType()->isIntegerTy() && declVTy->isIntegerTy()
                    && spillVal->getType() != declVTy) {
                    spillVal = ctx.builder.CreateZExtOrTrunc(spillVal, declVTy, "kv_set_vw");
                } else if (declVTy != nullptr && spillVal->getType()->isFloatingPointTy() && declVTy->isFloatingPointTy()
                    && spillVal->getType() != declVTy) {
                    spillVal = ctx.builder.CreateFPCast(spillVal, declVTy, "kv_set_vw");
                } else {
                    // Already the declared type, or not a scalar: spilled as it is.
                }
                llvm::AllocaInst* const tmp = ctx.createEntryAlloca(spillVal->getType(), "kv_val_tmp");
                static_cast<void>(ctx.builder.CreateStore(spillVal, tmp));
                valPtr = ctx.builder.CreateBitCast(tmp, i8p);
            }

            // ── db_indexed set-hook ─────────────────────────────────────────
            // Before the main set:
            //   1) load old struct via aiml_db_kv_get (may be null if new key)
            //   2) for each indexed field: remove old value from its index
            // After the main set:
            //   3) for each indexed field: add new value to its index
            std::vector<std::pair<std::string, CompilerContext::StructMember>> indexedFields;
            llvm::StructType* valStructTy = nullptr;
            if (ctx.classes.count(vName) != 0 && ctx.classes[vName].type != nullptr) {
                valStructTy = ctx.classes[vName].type;
                for (auto& [fname, mem] : ctx.classes[vName].members) {
                    if (mem.db_indexed) { indexedFields.push_back({fname, mem}); }
                }
            }

            auto emitIndexOp = [&](const std::string& opSym,
                                    const std::string& fname,
                                    const CompilerContext::StructMember& mem,
                                    llvm::Value* basePtr) {
                // basePtr is i8*; bitcast to struct type ptr and GEP to field.
                llvm::Value* typedBase = ctx.builder.CreateBitCast(
                    basePtr, llvm::PointerType::get(ctx.context, 0));
                llvm::Value* fldGep = ctx.builder.CreateStructGEP(
                    valStructTy, typedBase, mem.index);

                llvm::Value* fNameVal = ctx.builder.CreateGlobalString(fname);
                llvm::Function* idxLookup = ctx.getFunction(
                    "aiml_db_index_lookup", i8p, {i8p, i8p});
                llvm::Value* idxHandle = ctx.builder.CreateCall(
                    idxLookup, {kvPtr, fNameVal});
                llvm::Function* opFn = ctx.getFunction(
                    "aiml_db_index_" + opSym,
                    ctx.builder.getVoidTy(), {i8p, i8p, i8p});

                const std::string& fTy = mem.typeName;
                if (fTy == "string") {
                    llvm::Value* fVal = ctx.builder.CreateLoad(i8p, fldGep);
                    static_cast<void>(ctx.builder.CreateCall(opFn, {idxHandle, fVal, keyVal}));
                } else if (fTy == "i32") {
                    llvm::Value* fVal = ctx.builder.CreateLoad(i32, fldGep);
                    llvm::Value* fStr = StringUtils::intToString(ctx, fVal);
                    static_cast<void>(ctx.builder.CreateCall(opFn, {idxHandle, fStr, keyVal}));
                } else if (fTy == "i64") {
                    llvm::Value* fVal = ctx.builder.CreateLoad(i64, fldGep);
                    llvm::Value* fStr = StringUtils::int64ToString(ctx, fVal);
                    static_cast<void>(ctx.builder.CreateCall(opFn, {idxHandle, fStr, keyVal}));
                } else if (fTy.rfind("list<", 0) == 0) {
                    // list<T> indexed: walk each element, call op once per elem.
                    // For list<string> the element is i8* (the indexed string).
                    // For list<i32> we'd need intToString per elem — TODO.
                    std::string inner = fTy.substr(5, fTy.size() - 6);
                    if (inner != "string") { return; }  // V1: only list<string>
                    llvm::StructType* lstTy = static_cast<llvm::StructType*>(ctx.getLLVMType(fTy));
                    // spec/61 §5: a memV3 list FIELD holds the handle POINTER — load it before the
                    // GEPs, else the handle-pointer bytes are read as {size,data} → null/garbage crash
                    // (test_db_indexed_list_field).
                    llvm::Value* lstBase = fldGep;
                    if (ctx.memV3) { lstBase = ctx.builder.CreateLoad(i8p, fldGep, "idx_list_conh"); }
                    llvm::Value* sizePtr = ctx.builder.CreateStructGEP(lstTy, lstBase, 0);
                    llvm::Value* dataPtr = ctx.builder.CreateStructGEP(lstTy, lstBase, 2);
                    llvm::Value* size    = ctx.builder.CreateLoad(i32, sizePtr);
                    llvm::Value* data    = ctx.builder.CreateLoad(i8p, dataPtr);
                    // Loop: for (i=0; i<size; ++i) op(idx, data[i], key)
                    llvm::Function* parent = ctx.builder.GetInsertBlock()->getParent();
                    llvm::BasicBlock* loopH = llvm::BasicBlock::Create(ctx.context, "lstidx_h", parent);
                    llvm::BasicBlock* loopB = llvm::BasicBlock::Create(ctx.context, "lstidx_b", parent);
                    llvm::BasicBlock* loopE = llvm::BasicBlock::Create(ctx.context, "lstidx_e", parent);
                    llvm::AllocaInst* iAlloca = ctx.createEntryAlloca(i32, "lstidx_i");
                    static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iAlloca));
                    static_cast<void>(ctx.builder.CreateBr(loopH));
                    ctx.builder.SetInsertPoint(loopH);
                    llvm::Value* iCur = ctx.builder.CreateLoad(i32, iAlloca);
                    llvm::Value* cond = ctx.builder.CreateICmpSLT(iCur, size);
                    static_cast<void>(ctx.builder.CreateCondBr(cond, loopB, loopE));
                    ctx.builder.SetInsertPoint(loopB);
                    llvm::Value* elemGep = ctx.builder.CreateGEP(i8p, data, iCur);
                    llvm::Value* elem    = ctx.builder.CreateLoad(i8p, elemGep);
                    static_cast<void>(ctx.builder.CreateCall(opFn, {idxHandle, elem, keyVal}));
                    llvm::Value* iNext = ctx.builder.CreateAdd(iCur, ctx.builder.getInt32(1));
                    static_cast<void>(ctx.builder.CreateStore(iNext, iAlloca));
                    static_cast<void>(ctx.builder.CreateBr(loopH));
                    ctx.builder.SetInsertPoint(loopE);
                } else {
                    // No other case.
                }
                // Other types: silently skipped (validated at findings_by site).
            };

            if (!indexedFields.empty() && valStructTy != nullptr) {
                // Step 1: load old, if not null emit removes for each indexed field.
                llvm::Function* const getF = ctx.getFunction("aiml_db_kv_get", i8p, {i8p, i8p});
                llvm::Value* const oldPtr = ctx.builder.CreateCall(getF, {kvPtr, keyVal});
                llvm::Value* const oldNull = ctx.builder.CreateICmpEQ(
                    oldPtr, llvm::ConstantPointerNull::get(
                        llvm::PointerType::get(ctx.context, 0)));
                llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
                llvm::BasicBlock* const rmBB   = llvm::BasicBlock::Create(ctx.context, "kvset_idxrm", parent);
                llvm::BasicBlock* const contBB = llvm::BasicBlock::Create(ctx.context, "kvset_idxcont", parent);
                static_cast<void>(ctx.builder.CreateCondBr(oldNull, contBB, rmBB));
                ctx.builder.SetInsertPoint(rmBB);
                for (auto& [fname, mem] : indexedFields) {
                    emitIndexOp("remove", fname, mem, oldPtr);
                }
                static_cast<void>(ctx.builder.CreateBr(contBB));
                ctx.builder.SetInsertPoint(contBB);
            }

            llvm::Function* const f = ctx.getFunction("aiml_db_kv_set",
                ctx.builder.getVoidTy(), {i8p, i8p, i8p, i64});
            static_cast<void>(ctx.builder.CreateCall(f, {kvPtr, keyVal, valPtr, ctx.builder.getInt64(valSize)}));

            // Step 3: add new field values to indexes.
            if (!indexedFields.empty() && valStructTy != nullptr) {
                for (auto& [fname, mem] : indexedFields) {
                    emitIndexOp("add", fname, mem, valPtr);
                }
            }
            // spec/61 §8: set encodes a copy — an owned model temp argument is released.
            if (valSize != 0 && call->args.size() >= 2) {
                std::string mt = ownedModelCallType(call->args[1].get());
                if (!mt.empty()) { releaseModelValue(valPtr, mt); }
            }
            return nullptr;

        } else if ((methodName == "get" || methodName == "get_copy") && !argVals.empty()) {
            llvm::Value* const keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            // Both methods compile to the same runtime call (aiml_db_kv_get returns
            // the cache pointer). The distinction is enforced at the consumer
            // (visitDeclStmt): get_copy must pair with value-type T, plain get
            // must pair with ptr<T>.
            ctx.kvGetCalled = true;
            if (methodName == "get_copy") { ctx.kvGetCopy = true; }
            ctx.kvGetValueType = vName;
            llvm::Function* const f = ctx.getFunction("aiml_db_kv_get", i8p, {i8p, i8p});
            llvm::Value* retPtr = ctx.builder.CreateCall(f, {kvPtr, keyVal});
            if (valSize == 0) {
                // spec/61: aiml_db_kv_get returns a pointer into the Kv's storage — for a PERSISTENT
                // Kv that is the mmap, which a later db.checkpoint remaps (mremap MAYMOVE) → any bound
                // pointer dangles → teardown decref crashes (test_path_db_options/aiondb_kv_reopen).
                // Return an OWNED copy (str_dup) so the caller's string survives checkpoints and its
                // scope-drop frees its own heap, not the volatile cache. Null-safe (→ "").
                // spec/71 §3: a missing key is the default d of get(k, d), else null.  The result is
                // an owned dup either way (null stays null — no "" allocation).
                llvm::Value* src = retPtr;
                if (argVals.size() >= 2) {
                    llvm::Value* dv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
                    if (dv->getType() != i8p) { dv = ctx.builder.CreateBitCast(dv, i8p); }
                    src = ctx.builder.CreateSelect(ctx.builder.CreateIsNull(retPtr), dv, retPtr, "kv_get_src");
                }
                llvm::Value* owned = nullptr;
                {
                    llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
                    auto* const dupBB  = llvm::BasicBlock::Create(ctx.context, "kv_dup", parent);
                    auto* const joinBB = llvm::BasicBlock::Create(ctx.context, "kv_dup_join", parent);
                    llvm::BasicBlock* const fromBB = ctx.builder.GetInsertBlock();
                    static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateIsNull(src), joinBB, dupBB));
                    ctx.builder.SetInsertPoint(dupBB);
                    llvm::Value* const dup = ctx.builder.CreateCall(ctx.getFunction("aiml_str_dup", i8p, {i8p}), {src}, "kv_get_dup");
                    static_cast<void>(ctx.builder.CreateBr(joinBB));
                    ctx.builder.SetInsertPoint(joinBB);
                    llvm::PHINode* ph = ctx.builder.CreatePHI(i8p, 2, "kv_get_own");
                    ph->addIncoming(llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(i8p)), fromBB);
                    ph->addIncoming(dup, dupBB);
                    owned = ph;
                }
                // spec/61 §7: this dup is an OWNED fresh RC string (rc=1). Register it as an owned
                // string temp so the managed-string init/set-store MOVES it (adopts as-is) instead of
                // treating it as a borrow and applying an extra aiml_str_incref — a double-acquire that
                // left rc=1 after the single scope-drop decref → leak (22 B/call: handle_validate /
                // decl x = stringkv.get_copy(k)). A consuming decl/set/push/return removes it via
                // consumeStringTemp (one owned ref); an unconsumed transient is decref'd at stmt end.
                if (ctx.lifetimeDropsEnabled && !ctx.stmtTempStack.empty()) {
                    aimlTrackStringTemp(ctx, owned);
                }
                return ctx.ir_gen->wrap(owned); // string: owned char*
            }
            // spec/31: a missing key returns `null`.  Until 2026-11-01 the scalar path loaded
            // from it unchecked → SIGSEGV (backlog item 4), while the
            // string path via aiml_str_dup was already null-safe and returned "".
            // Now a miss returns the type's zero value (0 or 0.0).
            // spec/71 §3: ... or the default d of get(k, d).
            auto loadScalarOrZero = [&](llvm::Type* ty, const char* name) -> IRValue* {
                llvm::Value* missVal = llvm::Constant::getNullValue(ty);
                if (argVals.size() >= 2) {
                    missVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
                    if (missVal->getType() != ty) {
                        if (ty->isFloatingPointTy()) {
                            missVal = missVal->getType()->isFloatingPointTy() ? ctx.builder.CreateFPCast(missVal, ty)
                                                                             : ctx.builder.CreateSIToFP(missVal, ty);
                        }
                        else { missVal = ctx.builder.CreateSExtOrTrunc(missVal, ty); }
                    }
                }
                llvm::Function* parent = ctx.builder.GetInsertBlock()->getParent();
                auto* hitBB  = llvm::BasicBlock::Create(ctx.context, "kv_hit", parent);
                auto* missBB = llvm::BasicBlock::Create(ctx.context, "kv_miss", parent);
                auto* joinBB = llvm::BasicBlock::Create(ctx.context, "kv_join", parent);
                static_cast<void>(ctx.builder.CreateCondBr(ctx.builder.CreateIsNotNull(retPtr), hitBB, missBB));
                ctx.builder.SetInsertPoint(hitBB);
                llvm::Value* loaded = ctx.builder.CreateLoad(ty, retPtr, name);
                static_cast<void>(ctx.builder.CreateBr(joinBB));
                ctx.builder.SetInsertPoint(missBB);
                static_cast<void>(ctx.builder.CreateBr(joinBB));
                ctx.builder.SetInsertPoint(joinBB);
                llvm::PHINode* phi = ctx.builder.CreatePHI(ty, 2, name);
                phi->addIncoming(loaded, hitBB);
                phi->addIncoming(missVal, missBB);
                return ctx.ir_gen->wrap(phi);
            };
            if (vName == "f32") { return loadScalarOrZero(ctx.builder.getFloatTy(), "kv_f32"); }
            if (vName == "f64") { return loadScalarOrZero(ctx.builder.getDoubleTy(), "kv_f64"); }
            if (vName == "i64") { return loadScalarOrZero(ctx.builder.getInt64Ty(), "kv_i64"); }
            if (vName == "i32") { return loadScalarOrZero(i32, "kv_i32"); }
            if (argVals.size() >= 2) {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + className + ".get(k, default): a default exists for "
                          "scalar and string values; a missing " + vName + " is null — ask has(k) (spec/71 §3)");
                return ctx.ir_gen->getInt32(0);
            }
            return ctx.ir_gen->wrap(retPtr);

        } else if (methodName == "get_copy_at" && argVals.size() >= 2) {
            // get_copy_at(key, dst) — deep-copy into a CALLER-owned buffer `dst`
            // (spec/31 §6.7.2).  dst is a ptr<T> (pass {'&':[buf]} for a value-type
            // local/member, or a ptr<T> directly).  The runtime frees dst's prior
            // heap, then decodes a fresh independent copy into it (the struct shell is
            // reused; nested heap fields are re-decoded each call → no accumulation,
            // not zero allocation).  Returns i32: 1=copied, 0=missing key, -1=value
            // present but undecodable (schema mismatch/corrupt; dst left zero-inited).
            // Callers MUST only use dst when the result is 1.
            llvm::Value* const keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* const dstVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
            llvm::Function* const f = ctx.getFunction("aiml_db_kv_get_copy_at", i32, {i8p, i8p, i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {kvPtr, keyVal, dstVal}));

        } else if (methodName == "has" && !argVals.empty()) {
            llvm::Value* const keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Function* const f = ctx.getFunction("aiml_db_kv_has", i32, {i8p, i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {kvPtr, keyVal}));

        } else if (methodName == "keys") {
            // spec/71 §1.2: every live key, sorted → an owned list<string>.
            llvm::Value* const list = ctx.memV3
                ? static_cast<llvm::Value*>(ctx.builder.CreateCall(ctx.getFunction("aiml_list_handle_new", i8p, {}), {}, "kv_keys_handle"))
                : static_cast<llvm::Value*>(ctx.createEntryAlloca(ListImpl::getListStructType(ctx), "kv_keys_list"));
            ListImpl::initList(ctx, list, i8p, 8);
            static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_db_kv_keys_fill", i32, {i8p, i8p}), {kvPtr, list}));
            return ctx.ir_gen->wrap(list);

        } else if (methodName == "delete" && !argVals.empty()) {
            llvm::Value* const keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            // spec/71 §1.2: delete(k) → 1 if k was there, else 0.
            llvm::Value* const kvHad = ctx.builder.CreateCall(ctx.getFunction("aiml_db_kv_has", i32, {i8p, i8p}),
                                                        {kvPtr, keyVal}, "kv_had");

            // db_indexed delete-hook: load the row, remove from each index.
            // Note: must happen BEFORE the main delete because aiml_db_kv_get
            // returns an mmap-backed pointer that the delete invalidates.
            if (ctx.classes.count(vName) != 0 && ctx.classes[vName].type != nullptr) {
                llvm::StructType* const valStructTy = ctx.classes[vName].type;
                std::vector<std::pair<std::string, CompilerContext::StructMember>> indexedFields;
                for (auto& [fname, mem] : ctx.classes[vName].members) {
                    if (mem.db_indexed) { indexedFields.push_back({fname, mem}); }
                }
                if (!indexedFields.empty()) {
                    llvm::Function* const getF = ctx.getFunction("aiml_db_kv_get", i8p, {i8p, i8p});
                    llvm::Value* const oldPtr = ctx.builder.CreateCall(getF, {kvPtr, keyVal});
                    llvm::Value* const oldNull = ctx.builder.CreateICmpEQ(
                        oldPtr, llvm::ConstantPointerNull::get(
                            llvm::PointerType::get(ctx.context, 0)));
                    llvm::Function* const parent = ctx.builder.GetInsertBlock()->getParent();
                    llvm::BasicBlock* const rmBB   = llvm::BasicBlock::Create(ctx.context, "kvdel_idxrm", parent);
                    llvm::BasicBlock* const contBB = llvm::BasicBlock::Create(ctx.context, "kvdel_idxcont", parent);
                    static_cast<void>(ctx.builder.CreateCondBr(oldNull, contBB, rmBB));
                    ctx.builder.SetInsertPoint(rmBB);
                    for (auto& [fname, mem] : indexedFields) {
                        // Same emitIndexOp pattern as set-hook, but we're in a
                        // separate scope so we duplicate the per-field walk here.
                        llvm::Value* const typedBase = ctx.builder.CreateBitCast(
                            oldPtr, llvm::PointerType::get(ctx.context, 0));
                        llvm::Value* const fldGep = ctx.builder.CreateStructGEP(
                            valStructTy, typedBase, mem.index);
                        llvm::Value* const fNameVal = ctx.builder.CreateGlobalString(fname);
                        llvm::Function* const idxLookup = ctx.getFunction(
                            "aiml_db_index_lookup", i8p, {i8p, i8p});
                        llvm::Value* const idxHandle = ctx.builder.CreateCall(
                            idxLookup, {kvPtr, fNameVal});
                        llvm::Function* const idxRm = ctx.getFunction(
                            "aiml_db_index_remove",
                            ctx.builder.getVoidTy(), {i8p, i8p, i8p});

                        const std::string& fTy = mem.typeName;
                        if (fTy == "string") {
                            llvm::Value* const fVal = ctx.builder.CreateLoad(i8p, fldGep);
                            static_cast<void>(ctx.builder.CreateCall(idxRm, {idxHandle, fVal, keyVal}));
                        } else if (fTy == "i32") {
                            llvm::Value* const fVal = ctx.builder.CreateLoad(i32, fldGep);
                            llvm::Value* const fStr = StringUtils::intToString(ctx, fVal);
                            static_cast<void>(ctx.builder.CreateCall(idxRm, {idxHandle, fStr, keyVal}));
                        } else if (fTy == "i64") {
                            llvm::Value* const fVal = ctx.builder.CreateLoad(i64, fldGep);
                            llvm::Value* const fStr = StringUtils::int64ToString(ctx, fVal);
                            static_cast<void>(ctx.builder.CreateCall(idxRm, {idxHandle, fStr, keyVal}));
                        } else if (fTy.rfind("list<", 0) == 0 &&
                                   fTy.substr(5, fTy.size() - 6) == "string") {
                            llvm::StructType* const lstTy = static_cast<llvm::StructType*>(ctx.getLLVMType(fTy));
                            llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(lstTy, fldGep, 0);
                            llvm::Value* const dataPtr = ctx.builder.CreateStructGEP(lstTy, fldGep, 2);
                            llvm::Value* const size    = ctx.builder.CreateLoad(i32, sizePtr);
                            llvm::Value* const data    = ctx.builder.CreateLoad(i8p, dataPtr);
                            llvm::BasicBlock* const lh = llvm::BasicBlock::Create(ctx.context, "delidx_lh", parent);
                            llvm::BasicBlock* const lb = llvm::BasicBlock::Create(ctx.context, "delidx_lb", parent);
                            llvm::BasicBlock* const le = llvm::BasicBlock::Create(ctx.context, "delidx_le", parent);
                            llvm::AllocaInst* const iAlloca = ctx.createEntryAlloca(i32, "delidx_i");
                            static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), iAlloca));
                            static_cast<void>(ctx.builder.CreateBr(lh));
                            ctx.builder.SetInsertPoint(lh);
                            llvm::Value* const iCur = ctx.builder.CreateLoad(i32, iAlloca);
                            llvm::Value* const cond = ctx.builder.CreateICmpSLT(iCur, size);
                            static_cast<void>(ctx.builder.CreateCondBr(cond, lb, le));
                            ctx.builder.SetInsertPoint(lb);
                            llvm::Value* const elemGep = ctx.builder.CreateGEP(i8p, data, iCur);
                            llvm::Value* const elem    = ctx.builder.CreateLoad(i8p, elemGep);
                            static_cast<void>(ctx.builder.CreateCall(idxRm, {idxHandle, elem, keyVal}));
                            llvm::Value* const iNext = ctx.builder.CreateAdd(iCur, ctx.builder.getInt32(1));
                            static_cast<void>(ctx.builder.CreateStore(iNext, iAlloca));
                            static_cast<void>(ctx.builder.CreateBr(lh));
                            ctx.builder.SetInsertPoint(le);
                        } else {
                            // No other case.
                        }
                    }
                    static_cast<void>(ctx.builder.CreateBr(contBB));
                    ctx.builder.SetInsertPoint(contBB);
                }
            }

            llvm::Function* const f = ctx.getFunction("aiml_db_kv_delete",
                ctx.builder.getVoidTy(), {i8p, i8p});
            static_cast<void>(ctx.builder.CreateCall(f, {kvPtr, keyVal}));
            return ctx.ir_gen->wrap(kvHad);

        } else if (methodName == "clear") {
            llvm::Function* const f = ctx.getFunction("aiml_db_kv_clear",
                ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(f, {kvPtr}));
            return nullptr;

        } else if (methodName == "set_blob" && call->args.size() >= 2) {
            // kv.set_blob(key, buffer) — writes buffer data as single binary blob
            llvm::Value* const keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            // Resolve buffer alloca from arg[1] (local var or <.member)
            llvm::Value* bufAlloca = nullptr;
            if (auto* const varE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[1].get()); varE != nullptr) {
                std::string vn = varE->name;
                if (vn.find("<.") == 0) { vn = "this." + vn.substr(2); }
                const size_t dot = vn.find('.');
                std::string base = (dot != std::string::npos) ? vn.substr(0, dot) : vn;
                std::string prop = (dot != std::string::npos) ? vn.substr(dot + 1) : "";
                Symbol* const blobSym = resolveVariable(base);
                if (blobSym != nullptr && prop.empty()) {
                    bufAlloca = (blobSym->alloca_inst != nullptr)
                        ? static_cast<llvm::Value*>(blobSym->alloca_inst)
                        : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(blobSym->ir_alloca_inst));
                    // spec/61 §5: a memV3 buffer (LOCAL or GLOBAL) slot holds the handle POINTER, not
                    // the inline struct — load it so the StructGEPs below hit the {…,data} struct.
                    if (blobSym->is_byref_arg) {
                        bufAlloca = ctx.builder.CreateLoad(i8p, bufAlloca, "blob_conh");
                    }
                } else if (blobSym != nullptr && !prop.empty()) {
                    // struct member access — resolve class name (strip ref<> wrapper)
                    std::string clsName = blobSym->typeName;
                    if (clsName.find("ref<") == 0 && clsName.back() == '>') {
                        clsName = clsName.substr(4, clsName.size() - 5);
                    }
                    if (!clsName.empty() && ctx.classes.count(clsName) != 0) {
                        auto& ci = ctx.classes[clsName];
                        if (ci.members.count(prop) != 0) {
                            auto& mem = ci.members[prop];
                            llvm::Value* const parentAlloca = (blobSym->alloca_inst != nullptr)
                                ? static_cast<llvm::Value*>(blobSym->alloca_inst)
                                : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(blobSym->ir_alloca_inst));
                            // For ref<T>, load the pointer first, then GEP
                            if (blobSym->typeName.find("ref<") == 0) {
                                llvm::Value* const objPtr = ctx.builder.CreateLoad(i8p, parentAlloca, "this_ptr");
                                llvm::Value* const castPtr = ctx.builder.CreateBitCast(objPtr, ci.type->getPointerTo());
                                bufAlloca = ctx.builder.CreateStructGEP(ci.type, castPtr, mem.index, prop + "_ptr");
                            } else {
                                bufAlloca = ctx.builder.CreateStructGEP(ci.type, parentAlloca, mem.index, prop + "_ptr");
                            }
                        }
                    }
                } else {
                    // no other case
                }
            }
            if (bufAlloca == nullptr) {
                LOG_ERROR(ctx.fmtLoc() + "set_blob: second argument must be a buffer variable");
                return ctx.ir_gen->getInt32(0);
            }
            llvm::StructType* const bufType = llvm::cast<llvm::StructType>(ctx.getLLVMType("buffer"));
            // Extract data pointer and size from buffer struct
            llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(bufType, bufAlloca, 0);
            llvm::Value* const bufSize = ctx.builder.CreateLoad(i32, sizePtr, "buf_size");
            llvm::Value* const dataPtrPtr = ctx.builder.CreateStructGEP(bufType, bufAlloca, 4);
            llvm::Value* const dataPtr = ctx.builder.CreateLoad(i8p, dataPtrPtr, "buf_data");
            llvm::Function* const f = ctx.getFunction("aiml_db_kv_set_blob",
                ctx.builder.getVoidTy(), {i8p, i8p, i8p, i32});
            static_cast<void>(ctx.builder.CreateCall(f, {kvPtr, keyVal, dataPtr, bufSize}));
            return nullptr;

        } else if (methodName == "get_blob" && call->args.size() >= 2) {
            // kv.get_blob(key, buffer) — reads binary blob into buffer
            llvm::Value* const keyVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            // Resolve buffer alloca from arg[1] (local var or <.member)
            llvm::Value* bufAlloca = nullptr;
            if (auto* const varE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[1].get()); varE != nullptr) {
                std::string vn = varE->name;
                if (vn.find("<.") == 0) { vn = "this." + vn.substr(2); }
                const size_t dot = vn.find('.');
                std::string base = (dot != std::string::npos) ? vn.substr(0, dot) : vn;
                std::string prop = (dot != std::string::npos) ? vn.substr(dot + 1) : "";
                Symbol* const blobSym = resolveVariable(base);
                if (blobSym != nullptr && prop.empty()) {
                    bufAlloca = (blobSym->alloca_inst != nullptr)
                        ? static_cast<llvm::Value*>(blobSym->alloca_inst)
                        : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(blobSym->ir_alloca_inst));
                    // spec/61 §5: a memV3 buffer (LOCAL or GLOBAL) slot holds the handle POINTER, not
                    // the inline struct — load it so the StructGEPs below hit the {…,data} struct.
                    if (blobSym->is_byref_arg) {
                        bufAlloca = ctx.builder.CreateLoad(i8p, bufAlloca, "blob_conh");
                    }
                } else if (blobSym != nullptr && !prop.empty()) {
                    std::string clsName = blobSym->typeName;
                    if (clsName.find("ref<") == 0 && clsName.back() == '>') {
                        clsName = clsName.substr(4, clsName.size() - 5);
                    }
                    if (!clsName.empty() && ctx.classes.count(clsName) != 0) {
                        auto& ci = ctx.classes[clsName];
                        if (ci.members.count(prop) != 0) {
                            auto& mem = ci.members[prop];
                            llvm::Value* const parentAlloca = (blobSym->alloca_inst != nullptr)
                                ? static_cast<llvm::Value*>(blobSym->alloca_inst)
                                : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(blobSym->ir_alloca_inst));
                            if (blobSym->typeName.find("ref<") == 0) {
                                llvm::Value* const objPtr = ctx.builder.CreateLoad(i8p, parentAlloca, "this_ptr");
                                llvm::Value* const castPtr = ctx.builder.CreateBitCast(objPtr, ci.type->getPointerTo());
                                bufAlloca = ctx.builder.CreateStructGEP(ci.type, castPtr, mem.index, prop + "_ptr");
                            } else {
                                bufAlloca = ctx.builder.CreateStructGEP(ci.type, parentAlloca, mem.index, prop + "_ptr");
                            }
                        }
                    }
                } else {
                    // no other case
                }
            }
            if (bufAlloca == nullptr) {
                LOG_ERROR(ctx.fmtLoc() + "get_blob: second argument must be a buffer variable");
                return ctx.ir_gen->getInt32(0);
            }
            // Call C function: get_blob(kv, key, &out_size) -> data ptr
            llvm::AllocaInst* const outSizeAlloca = ctx.createEntryAlloca(i32, "blob_size");
            static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), outSizeAlloca));
            llvm::Function* const f = ctx.getFunction("aiml_db_kv_get_blob",
                i8p, {i8p, i8p, i8p});
            llvm::Value* const outSizePtr = ctx.builder.CreateBitCast(outSizeAlloca, i8p);
            llvm::Value* const blobPtr = ctx.builder.CreateCall(f, {kvPtr, keyVal, outSizePtr});
            llvm::Value* const blobSize = ctx.builder.CreateLoad(i32, outSizeAlloca, "blob_sz");
            // memcpy blob data into buffer's data region
            llvm::StructType* const bufType = llvm::cast<llvm::StructType>(ctx.getLLVMType("buffer"));
            llvm::Value* const dataPtrPtr = ctx.builder.CreateStructGEP(bufType, bufAlloca, 4);
            llvm::Value* const dataPtr = ctx.builder.CreateLoad(i8p, dataPtrPtr, "buf_data");
            llvm::Function* const memcpyFn = ctx.getFunction("memcpy", i8p, {i8p, i8p, ctx.getSizeType()});
            llvm::Value* const sz64 = ctx.builder.CreateZExtOrTrunc(blobSize, ctx.getSizeType());
            static_cast<void>(ctx.builder.CreateCall(memcpyFn, {dataPtr, blobPtr, sz64}));
            // Update buffer size + writeIndex to blob size
            llvm::Value* const sizePtr = ctx.builder.CreateStructGEP(bufType, bufAlloca, 0);
            static_cast<void>(ctx.builder.CreateStore(blobSize, sizePtr));
            llvm::Value* const writePtr = ctx.builder.CreateStructGEP(bufType, bufAlloca, 3);
            static_cast<void>(ctx.builder.CreateStore(blobSize, writePtr));
            // Reset readIndex to 0
            llvm::Value* const readPtr = ctx.builder.CreateStructGEP(bufType, bufAlloca, 2);
            static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(0), readPtr));
            // Return blob size (0 = not found)
            return ctx.ir_gen->wrap(blobSize);

        } else if (methodName == "iter") {
            // kv.iter() → iterator<string> (opaque i8* handle)
            llvm::Function* const f = ctx.getFunction("aiml_iter_create_kv", i8p, {i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {kvPtr}));

        } else if (methodName == "findings_by" || methodName == "finding_by") {
            // db_indexed lookup methods.  Compile-time checks:
            //   1. Arg-Count >= 2 (field_literal, search_value)
            //   2. First arg is a string LiteralExpr (no runtime field names in V1)
            //   3. Value-type has that field
            //   4. Field has db_indexed:true
            //   5. finding_by requires unique:true
            if (call->args.size() < 2) {
                LOG_ERROR(methodName + ": expected (field_name, value), got " +
                          std::to_string(call->args.size()) + " args");
                return ctx.ir_gen->getInt32(0);
            }
            auto* const lit = dynamic_cast<AIML::AST::LiteralExpr*>(call->args[0].get());
            if (lit == nullptr || lit->type != "string") {
                LOG_ERROR(methodName + ": first arg must be a string literal "
                          "(the field name).  Dynamic field names are not "
                          "supported in V1.");
                return ctx.ir_gen->getInt32(0);
            }
            std::string fieldName = lit->value;
            if (ctx.classes.count(vName) == 0) {
                LOG_ERROR(methodName + ": Kv value type '" + vName +
                          "' is unknown (no model/class registered)");
                return ctx.ir_gen->getInt32(0);
            }
            auto& vci = ctx.classes[vName];
            auto memIt = vci.members.find(fieldName);
            if (memIt == vci.members.end()) {
                LOG_ERROR(methodName + ": field '" + fieldName + "' does not "
                          "exist on model '" + vName + "'");
                return ctx.ir_gen->getInt32(0);
            }
            auto& mem = memIt->second;
            if (!mem.db_indexed) {
                LOG_ERROR(methodName + ": field '" + fieldName + "' on model '" +
                          vName + "' is not db_indexed.  Add "
                          "`{ db_indexed: true }` to the field declaration.");
                return ctx.ir_gen->getInt32(0);
            }
            if (methodName == "finding_by" && !mem.db_indexed_unique) {
                LOG_ERROR(ctx.fmtLoc() + "finding_by: field '" + fieldName + "' on model '" +
                          vName + "' is not unique.  Use findings_by, or add "
                          "`unique: true` to the modifier.");
                return ctx.ir_gen->getInt32(0);
            }

            // Resolve index handle at runtime: aiml_db_index_lookup(kv, field_name).
            llvm::Value* const fNameVal = ctx.builder.CreateGlobalString(fieldName);
            llvm::Function* const idxLookup = ctx.getFunction(
                "aiml_db_index_lookup", i8p, {i8p, i8p});
            llvm::Value* const idxHandle = ctx.builder.CreateCall(idxLookup, {kvPtr, fNameVal});

            // Convert search value to char* depending on field type.
            llvm::Value* searchVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
            const std::string& fTy = mem.typeName;
            if (fTy == "i32") {
                searchVal = StringUtils::intToString(ctx, searchVal);
            } else if (fTy == "i64") {
                searchVal = StringUtils::int64ToString(ctx, searchVal);
            }
            // string and list<string> already pass string args; other types
            // (f32/f64/bool) are caught here as we don't support them yet.
            else if (fTy != "string" && fTy.rfind("list<", 0) != 0) {
                LOG_ERROR(methodName + ": field '" + fieldName + "' has type '" +
                          fTy + "' which is not supported by db_indexed in V1");
                return ctx.ir_gen->getInt32(0);
            } else {
                // No other case.
            }

            if (methodName == "finding_by") {
                // Returns const char* (or "" if no match).
                llvm::Function* const f = ctx.getFunction(
                    "aiml_db_index_finding", i8p, {i8p, i8p});
                return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {idxHandle, searchVal}));
            }
            // findings_by: returns list<string> via out-param.
            // spec/61 §5 (memV3): list<string> is a refcounted HANDLE (aiml_list_handle_release).
            // Allocate a real heap handle — its {size,cap,data} struct pointer IS the out-param the
            // fill writes into (mirrors str.split). A STACK alloca would make the caller's binding
            // "own" stack memory → its scope-drop frees a stack pointer, and a direct
            // `return: [{ call: [<.arts.findings_by, …] }]` (MediaStore.art_owner_cards) would return
            // a by-value %list_string struct against a handle-ptr return type → invalid IR
            // ("return type does not match operand type of return inst").
            if (ctx.memV3) {
                llvm::Function* const nw = ctx.getFunction("aiml_list_handle_new", i8p, {});
                llvm::Value* const handle = ctx.builder.CreateCall(nw, {}, "findings_handle");
                ListImpl::initList(ctx, handle, i8p, 8);
                llvm::Function* const f = ctx.getFunction(
                    "aiml_db_index_findings", ctx.builder.getVoidTy(), {i8p, i8p, i8p});
                static_cast<void>(ctx.builder.CreateCall(f, {idxHandle, searchVal, handle}));
                return ctx.ir_gen->wrap(handle);
            }
            llvm::Type* const listTy = ctx.getLLVMType("list<string>");
            if (listTy == nullptr) {
                LOG_ERROR(methodName + ": list<string> type unavailable");
                return ctx.ir_gen->getInt32(0);
            }
            llvm::AllocaInst* const outList = ctx.createEntryAlloca(listTy, "findings_buf");
            // Initialize the list (size=0, capacity=0, data=null).
            static_cast<void>(ctx.builder.CreateStore(llvm::Constant::getNullValue(listTy), outList));
            llvm::Value* const outPtr = ctx.builder.CreateBitCast(outList, i8p);
            llvm::Function* const f = ctx.getFunction(
                "aiml_db_index_findings", ctx.builder.getVoidTy(), {i8p, i8p, i8p});
            static_cast<void>(ctx.builder.CreateCall(f, {idxHandle, searchVal, outPtr}));
            // Return the list struct by value (loaded from alloca).
            return ctx.ir_gen->wrap(ctx.builder.CreateLoad(listTy, outList, "findings_val"));
        } else {
            // No other case.
        }
        LOG_ERROR(ctx.fmtLoc() + "Unknown Kv method: " + methodName);
        return ctx.ir_gen->getInt32(0);
    }
    // ── iterator<T> methods ──────────────────────────────────────────────────
    else if (className.rfind("iterator<", 0) == 0 && className.back() == '>') {
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* const i32 = ctx.builder.getInt32Ty();
        llvm::Value* const iterPtr = ctx.builder.CreateLoad(i8p,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), "iter_ptr");

        if (methodName == "next") {
            llvm::Function* const f = ctx.getFunction("aiml_iter_next", i8p, {i8p});
            llvm::Value* const raw = ctx.builder.CreateCall(f, {iterPtr});
            // spec/54 §4 / spec/61 §4: next() yields a string VALUE — the runtime returns a borrowed
            // key c_str (no rc header), so materialize an owned rc string as a statement temp.
            llvm::Value* const own = ctx.builder.CreateCall(ctx.getFunction("aiml_str_dup", i8p, {i8p}), {raw}, "iter_key_own");
            if (!ctx.stmtTempStack.empty()) { aimlTrackStringTemp(ctx, own); }
            return ctx.ir_gen->wrap(own);

        } else if (methodName == "has_next") {
            llvm::Function* const f = ctx.getFunction("aiml_iter_has_next", i32, {i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {iterPtr}));

        } else if (methodName == "reset") {
            llvm::Function* const f = ctx.getFunction("aiml_iter_reset",
                ctx.builder.getVoidTy(), {i8p});
            static_cast<void>(ctx.builder.CreateCall(f, {iterPtr}));
            return nullptr;

        } else {
            // No other case.
        }
        LOG_ERROR(ctx.fmtLoc() + "Unknown iterator method: " + methodName);
        return ctx.ir_gen->getInt32(0);
    }
    // ── VecStore methods ──────────────────────────────────────────────────────
    else if (className == "VecStore") {
        llvm::Type* i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* i32 = ctx.builder.getInt32Ty();
        llvm::Type* ptrTy = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* const vsPtr = ctx.builder.CreateLoad(i8p,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), "vs_ptr");

        // Helper: get alloca for a VariableExpr argument (supports "var.field" property access)
        auto getArgAlloca = [&](size_t argIdx) -> llvm::Value* {
            if (argIdx >= call->args.size()) { return nullptr; }
            if (auto* varE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[argIdx].get()); varE != nullptr) {
                std::string vname = varE->name;
                // Try direct variable first
                Symbol* sym = resolveVariable(vname);
                if (sym != nullptr) {
                    return sym->alloca_inst != nullptr
                        ? static_cast<llvm::Value*>(sym->alloca_inst)
                        : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(sym->ir_alloca_inst));
                }
                // Try "base.field" → resolve base, then GEP to field
                size_t dot = vname.find('.');
                if (dot != std::string::npos) {
                    std::string base = vname.substr(0, dot);
                    std::string field = vname.substr(dot + 1);
                    Symbol* baseSym = resolveVariable(base);
                    if (baseSym != nullptr) {
                        std::string clsName = baseSym->typeName;
                        if (clsName.find("ref<") == 0 && clsName.back() == '>') {
                            clsName = clsName.substr(4, clsName.size() - 5);
                        }
                        if (!clsName.empty() && ctx.classes.count(clsName) != 0) {
                            auto& ci = ctx.classes[clsName];
                            if (ci.type != nullptr && ci.members.count(field) != 0) {
                                auto& mem = ci.members[field];
                                llvm::Value* parentAlloca = (baseSym->alloca_inst != nullptr)
                                    ? static_cast<llvm::Value*>(baseSym->alloca_inst)
                                    : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseSym->ir_alloca_inst));
                                if (baseSym->typeName.find("ref<") == 0) {
                                    llvm::Value* objPtr = ctx.builder.CreateLoad(i8p, parentAlloca, "obj_ptr");
                                    llvm::Value* castPtr = ctx.builder.CreateBitCast(objPtr, ci.type->getPointerTo());
                                    return ctx.builder.CreateStructGEP(ci.type, castPtr, mem.index, field + "_ptr");
                                }
                                return ctx.builder.CreateStructGEP(ci.type, parentAlloca, mem.index, field + "_ptr");
                            }
                        }
                    }
                }
            }
            return nullptr;
        };

        // Helper: get data ptr and size from list<f32> alloca
        auto getListDataAndSize = [&](llvm::Value* listAlloca)
                -> std::pair<llvm::Value*, llvm::Value*> {
            llvm::StructType* listTy = ListImpl::getListStructType(ctx);
            // spec/61 §5: a memV3 list local's slot holds the handle POINTER — load it so the GEPs hit
            // the {size,cap,data} struct, not the handle-pointer bytes (else vec insert/search read a
            // garbage size + data ptr → crash in aiml_db_vec_set, test_db Phase C).
            if (ctx.memV3) {
                auto* i8pH = ctx.builder.getInt8Ty()->getPointerTo();
                listAlloca = ctx.builder.CreateLoad(i8pH, listAlloca, "vec_list_conh");
            }
            llvm::Value* sizeFld = ctx.builder.CreateStructGEP(listTy, listAlloca, 0, "vsz_fld");
            llvm::Value* listSz  = ctx.builder.CreateLoad(i32, sizeFld, "list_sz");
            llvm::Value* dataFld = ctx.builder.CreateStructGEP(listTy, listAlloca, 2, "vdata_fld");
            llvm::Value* dataPtr = ctx.builder.CreateLoad(ptrTy, dataFld, "data_ptr");
            return {dataPtr, listSz};
        };

        if (methodName == "set" && call->args.size() >= 2) {
            // spec/71 §1.4: one vector per id — an existing id is overwritten.
            llvm::Value* const idStr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* const embedAlloca = getArgAlloca(1);
            if (embedAlloca == nullptr) { return ctx.ir_gen->getInt32(-1); }
            auto [dataPtr, listSz] = getListDataAndSize(embedAlloca);
            llvm::Function* const f = ctx.getFunction("aiml_db_vec_set",
                ctx.builder.getVoidTy(), {i8p, i8p, ptrTy, i32});
            static_cast<void>(ctx.builder.CreateCall(f, {vsPtr, idStr, dataPtr, listSz}));
            return nullptr;

        } else if (methodName == "delete" && !argVals.empty()) {
            llvm::Value* const idStr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Function* const f = ctx.getFunction("aiml_db_vec_delete", i32, {i8p, i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {vsPtr, idStr}, "vec_had"));

        } else if (methodName == "search" && call->args.size() >= 2) {
            llvm::Value* const queryAlloca = getArgAlloca(0);
            if (queryAlloca == nullptr) { return ctx.ir_gen->getInt32(-1); }
            auto [queryPtr, querySz] = getListDataAndSize(queryAlloca);
            llvm::Value* const kVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));

            // spec/61 §5: memV3 list results must own a real heap handle.
            // A stack GenericList is mistaken for a handle by the caller's
            // scope-drop, which reads a bogus refcount and may free the stack.
            // Keep the legacy alloca path for non-memV3 compilation.
            llvm::Value* const listAlloca = ctx.memV3
                ? static_cast<llvm::Value*>(ctx.builder.CreateCall(
                      ctx.getFunction("aiml_list_handle_new", i8p, {}), {}, "vecres_handle"))
                : static_cast<llvm::Value*>(ctx.createEntryAlloca(
                      ListImpl::getListStructType(ctx), "vecres_alloca"));
            ListImpl::initList(ctx, listAlloca, ptrTy, 8);

            llvm::Function* const f = ctx.getFunction("aiml_db_vec_search_checked",
                ctx.builder.getVoidTy(), {i8p, ptrTy, i32, i32, ptrTy});
            static_cast<void>(ctx.builder.CreateCall(f, {vsPtr, queryPtr, querySz, kVal, listAlloca}));
            return ctx.ir_gen->wrap(listAlloca);

        } else if (methodName == "len") {
            llvm::Function* const f = ctx.getFunction("aiml_db_vec_len", i32, {i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {vsPtr}));
        } else {
            // No other case.
        }
        LOG_ERROR(ctx.fmtLoc() + "Unknown VecStore method: " + methodName);
        return ctx.ir_gen->getInt32(0);
    }
    // ── TimeSeries<T> methods ─────────────────────────────────────────────────
    else if (className.rfind("TimeSeries<", 0) == 0 && className.back() == '>') {
        std::string elemName = className.substr(11, className.size() - 12);
        llvm::Type* const i8p   = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* const i32t  = ctx.builder.getInt32Ty();
        llvm::Type* const i64t  = ctx.builder.getInt64Ty();
        llvm::Type* const ptrTy = llvm::PointerType::get(ctx.context, 0);
        llvm::Value* const tsPtr = ctx.builder.CreateLoad(i8p,
            static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), "ts_ptr");

        // Helper: get alloca for VariableExpr arg (same pattern as store.insert)
        auto getTsArgAlloca = [&](size_t argIdx) -> llvm::Value* {
            if (argIdx >= call->args.size()) { return nullptr; }
            if (auto* varE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[argIdx].get()); varE != nullptr) {
                Symbol* sym = resolveVariable(varE->name);
                if (sym != nullptr) {
                    return sym->alloca_inst != nullptr
                        ? static_cast<llvm::Value*>(sym->alloca_inst)
                        : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(sym->ir_alloca_inst));
                }
            }
            return nullptr;
        };

        // Compute elem size from class info
        int64_t elemSize = ctx.ptrStride();   // spec/61 §5.7
        if (ctx.classes.count(elemName) != 0 && ctx.classes[elemName].type != nullptr) {
            llvm::DataLayout dl(ctx.module().getDataLayout());
            elemSize = static_cast<int64_t>(dl.getTypeAllocSize(ctx.classes[elemName].type));
        }

        if (methodName == "append" && call->args.size() >= 2) {
            llvm::Value* elemPtr = nullptr;
            if (llvm::Value* const alloca = getTsArgAlloca(0); alloca != nullptr) {
                elemPtr = ctx.builder.CreateBitCast(alloca, i8p);
            }
            if (elemPtr == nullptr && !argVals.empty()) {
                llvm::Value* const v = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
                if (v->getType()->isPointerTy()) {
                    elemPtr = ctx.builder.CreateBitCast(v, i8p);
                } else {
                    llvm::AllocaInst* const tmp = ctx.createEntryAlloca(v->getType(), "ts_tmp");
                    static_cast<void>(ctx.builder.CreateStore(v, tmp));
                    elemPtr = ctx.builder.CreateBitCast(tmp, i8p);
                }
            }
            if (elemPtr == nullptr) { return ctx.ir_gen->getInt32(-1); }

            // timestamp arg (may come as i32 — cast to i64)
            llvm::Value* tsVal = argVals.size() >= 2
                ? static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]))
                : ctx.builder.getInt64(0);
            if (tsVal->getType() != i64t) {
                tsVal = ctx.builder.CreateZExtOrTrunc(tsVal, i64t, "ts64");
            }

            llvm::Function* const f = ctx.getFunction("aiml_db_ts_append",
                ctx.builder.getVoidTy(), {i8p, i8p, i64t, i64t});
            static_cast<void>(ctx.builder.CreateCall(f, {tsPtr, elemPtr,
                ctx.builder.getInt64(elemSize), tsVal}));
            return nullptr;

        } else if (methodName == "at_time" && !argVals.empty()) {
            llvm::Value* tsVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            if (tsVal->getType() != i64t) {
                tsVal = ctx.builder.CreateZExtOrTrunc(tsVal, i64t, "at64");
            }
            llvm::Function* const f = ctx.getFunction("aiml_db_ts_at", i8p, {i8p, i64t});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {tsPtr, tsVal}));

        } else if (methodName == "range" && argVals.size() >= 2) {
            llvm::Value* fromV = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[0]));
            llvm::Value* toV   = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[1]));
            if (fromV->getType() != i64t) { fromV = ctx.builder.CreateZExtOrTrunc(fromV, i64t); }
            if (toV->getType()   != i64t) { toV   = ctx.builder.CreateZExtOrTrunc(toV,   i64t); }

            llvm::StructType* const listTy = ListImpl::getListStructType(ctx);
            llvm::Value* const listAlloca  = ctx.createEntryAlloca(listTy, "tsrange_alloca");
            ListImpl::initList(ctx, listAlloca, ptrTy, 8);

            llvm::Function* const f = ctx.getFunction("aiml_db_ts_range",
                ctx.builder.getVoidTy(), {i8p, i64t, i64t, ptrTy});
            static_cast<void>(ctx.builder.CreateCall(f, {tsPtr, fromV, toV, listAlloca}));
            return ctx.ir_gen->wrap(listAlloca);

        } else if (methodName == "len") {
            llvm::Function* const f = ctx.getFunction("aiml_db_ts_len", i32t, {i8p});
            return ctx.ir_gen->wrap(ctx.builder.CreateCall(f, {tsPtr}));
        } else {
            // No other case.
        }
        LOG_ERROR(ctx.fmtLoc() + "Unknown TimeSeries method: " + methodName);
        return ctx.ir_gen->getInt32(0);
    }
    // User Class Methods
    else if (!className.empty() && ctx.classes.count(className) != 0) {
         std::string mangledName = className + "_" + methodName;
         std::string resolvedMangled = mangledName;  // the name whose FunctionInfo we actually call
         llvm::Function* func = ctx.module().getFunction(mangledName);
         if (func == nullptr) {
             std::string currClass = className;
             while (!currClass.empty() && ctx.classes.count(currClass) != 0) {
                 std::string pName = ctx.classes[currClass].parentName;
                 if (!pName.empty()) {
                     currClass = pName;
                     func = ctx.module().getFunction(currClass + "_" + methodName);
                     if (func != nullptr) { resolvedMangled = currClass + "_" + methodName; break; }
                 } else {
                     break;
                 }
             }
         }
         if (func == nullptr) {
             // Chained field-method dispatch: e.g. c.mana_cost.put → fieldName="mana_cost", subMethod="put"
             const size_t chainDot = methodName.find('.');
             if (chainDot != std::string::npos) {
                 std::string fieldName = methodName.substr(0, chainDot);
                 std::string subMethod = methodName.substr(chainDot + 1);
                 auto& classInfo = ctx.classes[className];
                 auto fieldIt = classInfo.members.find(fieldName);
                 if (fieldIt != classInfo.members.end()) {
                     // Get GEP to the field within the struct
                     llvm::Value* rawBase = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                     // If base is a pointer (ref/ptr), load it first
                     auto* const baseElemRaw = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(baseElemTy));
                     if (baseElemRaw->isPointerTy()) {
                         rawBase = ctx.builder.CreateLoad(baseElemRaw, rawBase, "deref_this");
                     }
                     llvm::StructType* const structTy = classInfo.type;
                     llvm::Value* const fieldPtr = ctx.builder.CreateStructGEP(structTy, rawBase, fieldIt->second.index, fieldName + "_ptr");

                     // Create a temporary Symbol for the field, then recursively dispatch
                     Symbol fieldSym;
                     fieldSym.ir_alloca_inst = ctx.ir_gen->wrap(static_cast<llvm::Value*>(fieldPtr));
                     fieldSym.typeName = fieldIt->second.typeName;
                     fieldSym.ir_type = ctx.ir_gen->getPointerTy();
                     // spec/61 §5 Option B (memV3): a list<T>/cascade<X> field is a POINTER to a
                     // handle. Mark the temp as is_byref_arg with the list struct as element type so
                     // method dispatch derefs the slot once → the handle (the {size,cap,data} ptr).
                     const bool memV3ListFld = ctx.memV3 &&
                         (fieldSym.typeName.rfind("list<", 0) == 0 || fieldSym.typeName.rfind("cascade<", 0) == 0)
                         && fieldSym.typeName.back() == '>';
                     const bool memV3MapFld = ctx.memV3 &&
                         fieldSym.typeName.rfind("map<", 0) == 0 && fieldSym.typeName.back() == '>';
                     const bool memV3BufFld = ctx.memV3 && (fieldSym.typeName == "buffer" ||
                         (fieldSym.typeName.rfind("buffer<", 0) == 0 && fieldSym.typeName.back() == '>'));
                     if (memV3BufFld) {
                         fieldSym.is_byref_arg = true;
                         fieldSym.ir_element_type = ctx.ir_gen->wrapType(ctx.getLLVMType("buffer"));
                     } else if (memV3ListFld) {
                         fieldSym.is_byref_arg = true;
                         fieldSym.ir_element_type = ctx.ir_gen->wrapType(ListImpl::getListStructType(ctx));
                     } else if (memV3MapFld) {
                         // Map struct type: parse map<K:V> for the k/v LLVM types.
                         std::string minner = fieldSym.typeName.substr(4, fieldSym.typeName.length() - 5);
                         const size_t mcolon = minner.find(':');
                         std::string mkName = (mcolon == std::string::npos) ? minner : minner.substr(0, mcolon);
                         std::string mvName = (mcolon == std::string::npos) ? std::string("i32") : minner.substr(mcolon + 1);
                         auto* const i8pT = ctx.builder.getInt8Ty()->getPointerTo();
                         llvm::Type* mkTy = static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(mkName)));
                         llvm::Type* mvTy = ctx.isRefcountModel(mvName) ? i8pT
                             : static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ctx.ir_gen->resolveType(mvName)));
                         if (mkTy == nullptr) { mkTy = ctx.builder.getInt32Ty(); }
                         if (mvTy == nullptr) { mvTy = ctx.builder.getInt32Ty(); }
                         fieldSym.is_byref_arg = true;
                         fieldSym.ir_element_type = ctx.ir_gen->wrapType(MapImpl::getMapStructType(ctx, mkTy, mvTy));
                     } else {
                         fieldSym.ir_element_type = ctx.ir_gen->wrapType(fieldIt->second.type);
                     }
                     return visitObjectMethodCall(baseName + "." + fieldName, subMethod, &fieldSym, call);
                 }
             }
             LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Unknown method: " + className + "_" + methodName);
             return ctx.ir_gen->getInt32(0);
         }
         // spec/61 §3.1 caller-move for a DIRECT method call: an argument passed to a
         // `consumed` parameter is moved into the callee — remove the caller's scope-drop
         // (safe: at worst a leak, never a double-free). argLifetimes includes the implicit
         // `this` at index 0, so explicit call->args[j] lines up with argLifetimes[j+1].
         if (ctx.lifetimeDropsEnabled) {
             auto mfit = ctx.functions.find(resolvedMangled);
             for (auto& a : call->args) { moveIteratorArg(a.get()); }   // spec/61 class 4: iterator argument moves
             if (mfit != ctx.functions.end() && !mfit->second.argLifetimes.empty()) {
                 const auto& lifos = mfit->second.argLifetimes;
                 for (size_t j = 0; j < call->args.size() && (j + 1) < lifos.size(); ++j) {
                     if (lifos[j + 1] != "consumed") { continue; }
                     if ((j + 1) < mfit->second.argTypeNames.size()
                         && (isCoownedArgument(mfit->second.argTypeNames[j + 1]) || mfit->second.argTypeNames[j + 1].rfind("ptr<", 0) == 0)) { continue; }
                     consumeLocalDrop(call->args[j].get());
                     // directly-passed interpolation temp moved into the callee (see the
                     // free-function path) — remove it from the statement-temp decref list.
                     if (j < argVals.size()) {
                         consumeStringTemp(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVals[j])));
                     }
                 }
             }
             if (ctx.memV3 && mfit != ctx.functions.end()) {   // spec/61 §8: ptr<T> parameters take the box
                 const auto& mf = mfit->second;
                 for (size_t j = 0; j < call->args.size() && (j + 1) < mf.argTypeNames.size(); ++j) {
                     movePtrArg(call->args[j].get(), mf.argTypeNames[j + 1], methodName,
                                (j + 1) < mf.argNames.size() ? mf.argNames[j + 1] : "");
                 }
             }
         }
         IRValue* thisPtr = baseAlloca;
         if (baseElemTy->isPointer()) {
             thisPtr = ctx.ir_gen->createLoad(baseElemTy, baseAlloca, "this_ptr");
         }
         if (thisPtr == nullptr) { return ctx.ir_gen->getInt32(0); }
         llvm::Type* const expectedThisTy = func->getFunctionType()->getParamType(0);
         llvm::Value* rawThis = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(thisPtr));
         if (rawThis->getType() != expectedThisTy) {
             rawThis = ctx.builder.CreateBitCast(rawThis, expectedThisTy, "this_cast");
             thisPtr = ctx.ir_gen->wrap(rawThis);
         }
         std::vector<IRValue*> methodArgs;
         methodArgs.push_back(thisPtr);
         // Implicit ptr<Concrete> → ptr<Interface> upcast per arg, by checking
         // expected LLVM param type vs source AIML type.
         llvm::FunctionType* const fnTy = func->getFunctionType();
         for (size_t i = 0; i < argVals.size(); ++i) {
             IRValue* a = argVals[i];
             // Param index in fnTy: +1 for `this`.
             const size_t paramIdx = i + 1;
             llvm::Type* const expected = (paramIdx < fnTy->getNumParams())
                 ? fnTy->getParamType(paramIdx) : nullptr;
             if (expected != nullptr && expected->isStructTy()) {
                 auto* const expectedSt = llvm::cast<llvm::StructType>(expected);
                 if (expectedSt->hasName() &&
                     expectedSt->getName().starts_with("AimlFatPtr_") &&
                     i < call->args.size()) {
                     // declaredTypeOfExpr instead of resolveVariable: that way the
                     // upcast also applies to DOTTED access — in particular to
                     // a classgroup instance (`grp.handler`), whose type is in
                     // no symbol but in the member of the container
                     // class.  Without that the instance arrived as a bare pointer
                     // and the IR verifier failed (fat pointer expected).
                     const std::string srcTy =
                         declaredTypeOfExpr(call->args[i].get());
                     llvm::Value* const rawArg = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(a));
                     bool upcast = false;
                     if (!srcTy.empty()) {
                         if (llvm::Value* const fat = buildInterfaceUpcast(rawArg, srcTy, expectedSt); fat != nullptr) {
                             a = ctx.ir_gen->wrap(fat);
                             upcast = true;
                         }
                     }
                     // A bare object pointer where a fat pointer is expected would
                     // crash at the first interface call; say so at compile time,
                     // like the free-function path (coerceArgs) does.
                     if (!upcast && rawArg->getType()->isPointerTy()) {
                         const std::string iface = expectedSt->getName().str().substr(11);
                         LOG_ERROR(ctx.fmtLoc() + "argument " + std::to_string(i + 1) +
                                   " cannot be passed as " + iface +
                                   (srcTy.empty()
                                      ? " — the argument's type is not resolvable here; pass a typed local"
                                      : " — '" + srcTy + "' does not declare `implements: [" + iface + "]`"));
                     }
                 }
             }
             // "expected ptr, got struct" coercion — mirrors coerceArgs() for
             // free-function calls.  Common case: caller passes a local
             // variable typed list<T>/map<K:V>; visitExpression returned the
             // loaded struct value, but callee parameter is `ptr` (struct
             // arg passed by reference).  Re-evaluate as lvalue (alloca-ptr).
             //
             // SUBTLETY: when the source symbol is itself a by-ref param
             // (sym->is_byref_arg), its alloca holds a POINTER, not the
             // struct.  Address-of-alloca would be ptr-to-ptr-to-struct
             // (one indirection too many).  In that case we must LOAD the
             // pointer from the alloca and pass *that* as ptr-to-struct.
             // Repro: tests/test_class_method_chain_list_arg.aiml.
             if (expected != nullptr && expected->isPointerTy() && i < call->args.size()) {
                 llvm::Value* const rawArg = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(a));
                 if (rawArg != nullptr && rawArg->getType()->isStructTy()) {
                     // plain variable OR dotted member-access (out.card) → address.
                     std::string lvTy;
                     if (IRValue* const addr = emitLValueAddress(call->args[i].get(), lvTy); addr != nullptr) {
                         llvm::Value* passVal = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(addr));
                         if (passVal->getType() != expected) {
                             passVal = ctx.builder.CreateBitCast(passVal, expected);
                         }
                         a = ctx.ir_gen->wrap(passVal);
                     }
                 }
             }
             // A struct-returning call used as a by-value struct argument arrives as the pointer to
             // its result temp (method_struct_tmp above) → load the value.
             //
             // This must accept ANY pointer, not just an alloca of exactly `expected`, and mirrors
             // coerceArgs() for free functions (the isStructTy/isPointerTy branch there).  `get` on
             // a list of models yields an ELEMENT pointer (a GEP into the data buffer, spec/10
             // "Struct/Model Elements in Lists"), so the alloca-only form let it through unloaded:
             // `{ call: [<.line, { call: [<.scores.get, 0] }] }` reached LLVM as
             // `call @Holder_line(ptr, ptr)` against a by-value struct parameter and the module
             // failed verification ("Call parameter type does not match function signature"),
             // while the same call through an intermediate local worked.
             if (expected != nullptr && expected->isStructTy() && i < call->args.size()) {
                 llvm::Value* const rawArg = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(a));
                 if (rawArg != nullptr && rawArg->getType()->isPointerTy()) {
                     a = ctx.ir_gen->wrap(ctx.builder.CreateLoad(expected, rawArg, "struct_arg_val"));
                 }
             }
             // the same numeric conversion as for free functions (spec/13 §6)
             if (expected != nullptr && (expected->isIntegerTy() || expected->isFloatingPointTy())) {
                 a = ctx.ir_gen->wrap(convertNumericArg(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(a)), expected,
                                                        i < call->args.size() ? call->args[i].get() : nullptr,
                                                        call->functionName, i));
             }
             // Hard type-mismatch guard (mirrors coerceArgs() for free functions):
             // a numeric parameter (i32/enum/bool/float) receiving a pointer value
             // (e.g. a string literal) is never valid — report it HERE with a
             // source location instead of failing later in the LLVM IR verifier.
             if (expected != nullptr && (expected->isIntegerTy() || expected->isFloatingPointTy())) {
                 llvm::Value* const rawA = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(a));
                 if (rawA != nullptr && rawA->getType()->isPointerTy()) {
                     std::string hint =
                         expected->isIntegerTy()
                             ? " — passing a string/pointer where an integer- or "
                               "enum-typed argument is expected; use EnumType.<value> "
                               "or an int literal"
                             : " — passing a string/pointer where a float-typed "
                               "argument is expected";
                     LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Call to '" +
                               func->getName().str() + "': argument " +
                               std::to_string(i + 1) + " type mismatch" + hint);
                 }
             }
             methodArgs.push_back(a);
         }
         // Inside a try block a method call must be an `invoke` unwinding to the
         // catch landingpad — otherwise an exception thrown by the callee (e.g.
         // persist_from_req → InvalidCascadeException) sails past the handler
         // (uncaught → AOT std::terminate).  Same fix as the free-function path.
         transferCallArgumentTemps(methodSignature, argVals);
         IRValue* callResult = nullptr;
         if (llvm::BasicBlock* const ud = unwindDest(true); ud != nullptr) {
             llvm::BasicBlock* const contBB = llvm::BasicBlock::Create(
                 ctx.context, "invoke_cont",
                 ctx.builder.GetInsertBlock()->getParent());
             IRBlock* const contWrapped  = ctx.ir_gen->wrapBlock(contBB);
             IRBlock* const catchWrapped = ctx.ir_gen->wrapBlock(ud);
             const std::string invName =
                 func->getReturnType()->isVoidTy() ? "" : "call_method";
             callResult = ctx.ir_gen->createInvoke(
                 func->getName().str(), contWrapped, catchWrapped, methodArgs, invName);
             ctx.builder.SetInsertPoint(contBB);
         } else {
             callResult = ctx.ir_gen->createCall(func->getName().str(), methodArgs, "call_method");
         }
         finishCallArguments(call, argVals);
         // If the method returns a struct (list<T>, model, etc.), store the value
         // into a temporary alloca and return the pointer.  This matches what
         // builtin handlers do and what visitSetStmt/visitDeclStmt expect for
         // memcpy-based struct assignment.
         if (callResult != nullptr) {
             llvm::Value* const raw = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(callResult));
             if (raw != nullptr && raw->getType()->isStructTy()) {
                 llvm::AllocaInst* const tmp = ctx.createEntryAlloca(raw->getType(), "method_struct_tmp");
                 static_cast<void>(ctx.builder.CreateStore(raw, tmp));
                 return ctx.ir_gen->wrap(static_cast<llvm::Value*>(tmp));
             }
             // spec/61 §3.2 Part 2: a `producer` METHOD returning a fresh STRING used as a transient
             // sub-expression must be decref'd at statement end (see the free-function path). A
             // consuming decl/set/push/return removes it via consumeStringTemp first.
             //
             // What is asked is the RECEIVER'S CLASS, not the bare
             // method name: `stringProducerFns` is keyed flat by name,
             // and methods of the same name in different
             // classes are the normal case (`render`, `init`, `run`, `size`).
             // Before, ONE string-returning `render` method
             // anywhere in the compilation unit was enough for a VOID call
             // `screen.render` to be tracked as a string temporary — and the
             // compiler crashed in createEntryAlloca (SIGSEGV, measured
             // 2026-10-12; tests/test_same_method_name_two_classes.aiml).
             bool producerHere = false;
             if (sym != nullptr && !sym->className.empty() && ctx.classes.count(sym->className) != 0) {
                 auto& recvClass = ctx.classes[sym->className];
                 auto mit = recvClass.methods.find(methodName);
                 if (mit != recvClass.methods.end()) {
                     producerHere = (mit->second.returnTypeName == "string");
                 }
                 else {
                     producerHere = ctx.stringProducerFns.count(methodName) > 0;
                 }
             } else {
                 producerHere = ctx.stringProducerFns.count(methodName) > 0;
             }
             // In addition, the guard on the value itself: a void call has
             // nothing to track.  A name resolution can be wrong, but that must
             // never turn into a crash.
             if (ctx.lifetimeDropsEnabled && producerHere
                 && !func->getReturnType()->isVoidTy()
                 && raw->getType()->isPointerTy()
                 && !ctx.stmtTempStack.empty()) {
                 aimlTrackStringTemp(ctx, raw);
             }
         }
         return callResult;
    } else {
        // No other case.
    }

    // Suppress the follow-up message if the TYPE of the variable was already
    // reported as unknown: otherwise a single type error produces one
    // message per method call, and the actual cause gets lost in them
    // (measured: 5 type errors -> 8 follow-up errors).  spec/49.
    if (Symbol* const baseSym = resolveVariable(baseName); baseSym != nullptr) {
        if (ctx.unknownTypeNames.count(baseSym->typeName) != 0) {
            return ctx.ir_gen->getInt32(0);
        }
    }
    LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "Unknown method: " + methodName + " on variable " + baseName);
    return ctx.ir_gen->getInt32(0);
}
IRValue* Compiler::visitSysNamespaceCall(const std::string& baseName, const std::string& methodName, const std::vector<IRValue*>& argVals) {
    auto nsIt = ctx.namespaces.find(baseName);
    if (nsIt != ctx.namespaces.end()) {
        auto funcIt = nsIt->second.builtinFuncs.find(methodName);
        if (funcIt != nsIt->second.builtinFuncs.end()) {
            // spec/23: a function without parameters used to drop its arguments
            // without a word — `sys.env("HOME")` compiled and handed out the map.
            if (!argVals.empty() && nsIt->second.noArgFuncs.count(methodName) != 0) {
                const std::string name = baseName + "." + methodName;
                LOG_ERROR(ctx.fmtLoc(ctx.currentCall != nullptr ? ctx.currentCall->sourceNode : YAML::Node()) + "'" + name
                          + "' takes no arguments, got " + std::to_string(argVals.size()) + "."
                          + (name == "sys.env" ? std::string("  ") + kSysEnvHint : std::string()));
                return ctx.ir_gen->getInt32(0);
            }
            IRValue* const result = funcIt->second(ctx, argVals);
            // Void handlers return nullptr — promote to i32(0) so the caller
            // knows the method was found and handled (nullptr = "not found").
            return result != nullptr ? result : ctx.ir_gen->getInt32(0);
        }
    }
    return nullptr; // No matching handler — caller tries FQN fallback
}

// ---------------------------------------------------------------------------
// sys.serialize / sys.deserialize
// Intercepted before eager arg evaluation so we can inspect argument types.
// ---------------------------------------------------------------------------
IRValue* Compiler::visitSysSerializeCall(const std::string& method, CallExpr* call) {

    if (method == "serialize") {
        if (call->args.empty()) {
            return ctx.ir_gen->wrap(ctx.builder.CreateGlobalString(""));
        }

        // Resolve argument type and symbol from the symbol table
        std::string argType;
        Symbol* argSym = nullptr;
        if (auto* const var = dynamic_cast<VariableExpr*>(call->args[0].get()); var != nullptr) {
            argSym = resolveVariable(var->name);
            if (argSym != nullptr) { argType = argSym->typeName; }
        }

        // any → compiler error
        if (argType == "any") {
            LOG_ERROR(ctx.fmtLoc() + "sys.serialize: 'any' type is not serialisable");
            return ctx.ir_gen->wrap(ctx.builder.CreateGlobalString("(error)"));
        }

        llvm::Value* stylePtr = nullptr;
        // spec/29 §5.2a: the style may be the SECOND argument —
        // `sys.serialize(value, style)` —, not only after an explicit
        // type name.  Until 2026-10-18 the short form was SILENTLY discarded: no
        // error, just no effect (measured with `pretty` as well as `bare`).
        // This is not ambiguous: a JsonStyle is a variable of that type,
        // a type name a literal.
        bool styleIsSecondArg = false;
        if (call->args.size() == 2) {
            if (auto* const maybeStyle = dynamic_cast<VariableExpr*>(call->args.back().get()); maybeStyle != nullptr) {
                Symbol* const sym = resolveVariable(maybeStyle->name);
                styleIsSecondArg = (sym != nullptr && sym->typeName == "JsonStyle");
            }
        }
        if (call->args.size() >= 3 || styleIsSecondArg) {
            if (auto* const styleVar = dynamic_cast<VariableExpr*>(call->args.back().get()); styleVar != nullptr) {
                Symbol* const styleSym = resolveVariable(styleVar->name);
                if (styleSym != nullptr && styleSym->typeName == "JsonStyle") {
                    IRValue* const baseAlloca = (styleSym->ir_alloca_inst != nullptr)
                        ? styleSym->ir_alloca_inst : ctx.ir_gen->wrap(styleSym->alloca_inst);
                    stylePtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
                } else {
                    LOG_ERROR(ctx.fmtLoc() + "sys.serialize: optional style argument must be a JsonStyle variable");
                    return ctx.ir_gen->wrap(ctx.builder.CreateGlobalString("(error)"));
                }
            } else {
                LOG_ERROR(ctx.fmtLoc() + "sys.serialize: optional style argument must be a JsonStyle variable");
                return ctx.ir_gen->wrap(ctx.builder.CreateGlobalString("(error)"));
            }
        }

        // ptr<T> → auto-deref: load the pointer value, serialize as T
        if (argType.rfind("ptr<", 0) == 0 && argType.back() == '>') {
            std::string innerType = argType.substr(4, argType.size() - 5);
            if (!SerializeImpl::isSerializable(ctx, innerType)) {
                LOG_ERROR(ctx.fmtLoc() + "sys.serialize: ptr<" + innerType + "> inner type is not serialisable");
                return ctx.ir_gen->wrap(ctx.builder.CreateGlobalString("(error)"));
            }
            if (argSym != nullptr) {
                IRValue* const baseAlloca = (argSym->ir_alloca_inst != nullptr)
                    ? argSym->ir_alloca_inst : ctx.ir_gen->wrap(argSym->alloca_inst);
                llvm::Value* const ptrVal = ctx.builder.CreateLoad(
                    llvm::PointerType::get(ctx.context, 0),
                    static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), "deref_ptr");
                return ctx.ir_gen->wrap(SerializeImpl::serialize(ctx, ptrVal, innerType, stylePtr));
            }
        }

        // AIML v2: a refcount-MODEL local's alloca holds a %M* (pointer to the object), NOT an
        // inline struct — so serialize the LOADED pointer, exactly like the ptr<T> case above.
        // Passing the alloca (a pointer-to-%M*) makes SerializeImpl read the %M* bytes as the first
        // struct field → empty/garbage output (the ability-text cache produced identical keys →
        // false cache hits + a read-past-buffer SIGSEGV). See probe_ser.aiml.
        if (argSym != nullptr && ctx.isRefcountModel(argType)) {
            if (!SerializeImpl::isSerializable(ctx, argType)) {
                LOG_ERROR(ctx.fmtLoc() + "sys.serialize: type '" + argType + "' is not serialisable");
                return ctx.ir_gen->wrap(ctx.builder.CreateGlobalString("(error)"));
            }
            IRValue* const baseAlloca = (argSym->ir_alloca_inst != nullptr)
                ? argSym->ir_alloca_inst : ctx.ir_gen->wrap(argSym->alloca_inst);
            llvm::Value* const objVal = ctx.builder.CreateLoad(
                llvm::PointerType::get(ctx.context, 0),
                static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca)), "ser_modelptr");
            return ctx.ir_gen->wrap(SerializeImpl::serialize(ctx, objVal, argType, stylePtr));
        }

        // Validate serializability
        bool unserializable = false;
        if (!argType.empty()) { unserializable = !SerializeImpl::isSerializable(ctx, argType); }
        if (unserializable) {
            LOG_ERROR(ctx.fmtLoc() + "sys.serialize: type '" + argType + "' is not serialisable");
            return ctx.ir_gen->wrap(ctx.builder.CreateGlobalString("(error)"));
        }

        // Structs, lists, maps: pass alloca pointer directly (not loaded value)
        const bool needsAlloca = !argType.empty() && argSym != nullptr &&
            (ctx.classes.count(argType) != 0 ||
             argType.find("list<") == 0 ||
             argType.find("map<")  == 0);

        if (needsAlloca) {
            IRValue* const baseAlloca = (argSym->ir_alloca_inst != nullptr)
                ? argSym->ir_alloca_inst : ctx.ir_gen->wrap(argSym->alloca_inst);
            llvm::Value* rawAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
            // spec/61 §5 (memV3): a list/map/buffer local is a HANDLE — its slot holds a POINTER to the
            // {size,cap,data} part, which is exactly what emitSerializeList/Map expects. Passing the
            // alloca ADDRESS here (correct only under OFF, where the alloca IS the inline struct) makes
            // the serializer read the handle-pointer's bytes as {size,cap,data} → `size` becomes the low
            // 32 bits of a heap address (ASLR) → garbage/huge count → non-deterministic SIGSEGV
            // (test_json_style_serialize, test_serialize_ext). Load the handle under memV3.
            if (ctx.memV3 && ctx.isMemV3ContainerHandle(argType)) {
                rawAlloca = ctx.builder.CreateLoad(
                    llvm::PointerType::get(ctx.context, 0), rawAlloca, "ser_list_handle");
            }
            return ctx.ir_gen->wrap(SerializeImpl::serialize(ctx, rawAlloca, argType, stylePtr));
        }

        // Scalars and enums: evaluate expression to get the loaded value
        IRValue* const argVal = visitExpression(call->args[0].get());
        if (argVal == nullptr) { return ctx.ir_gen->wrap(ctx.builder.CreateGlobalString("")); }
        llvm::Value* const val = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(argVal));

        return ctx.ir_gen->wrap(SerializeImpl::serialize(ctx, val, argType, stylePtr));

    } else if (method == "deserialize") {
        // Requires at least one argument (the source string).
        if (call->args.empty()) {
            LOG_ERROR(ctx.fmtLoc() + "sys.deserialize: requires at least one argument (source string)");
            return ctx.ir_gen->getInt32(0);
        }

        // Type is taken from explicit 2nd string-literal arg, or inferred from
        // the set-statement target variable type (ctx.deserializeTargetType).
        std::string typeName;
        if (call->args.size() > 1) {
            if (auto* const lit = dynamic_cast<LiteralExpr*>(call->args[1].get()); lit != nullptr) {
                typeName = lit->value;
            }
            else {
                LOG_ERROR(ctx.fmtLoc() + "sys.deserialize: second argument must be a string literal type name");
                return ctx.ir_gen->getInt32(0);
            }
        } else {
            typeName = ctx.deserializeTargetType;
        }

        if (typeName.empty()) {
            LOG_ERROR(ctx.fmtLoc() + "sys.deserialize: type cannot be inferred — provide a second argument or use inside a typed set statement");
            return ctx.ir_gen->getInt32(0);
        }

        IRValue* const strVal = visitExpression(call->args[0].get());
        if (strVal == nullptr) { return ctx.ir_gen->getInt32(0); }
        llvm::Value* const src = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(strVal));

        // any → compiler error
        if (typeName == "any") {
            LOG_ERROR(ctx.fmtLoc() + "sys.deserialize: 'any' type is not serialisable");
            return ctx.ir_gen->getInt32(0);
        }

        // ptr<T> → deserialize as T, return heap pointer directly
        if (typeName.rfind("ptr<", 0) == 0 && typeName.back() == '>') {
            std::string innerType = typeName.substr(4, typeName.size() - 5);
            if (!SerializeImpl::isSerializable(ctx, innerType)) {
                LOG_ERROR(ctx.fmtLoc() + "sys.deserialize: ptr<" + innerType + "> inner type is not serialisable");
                return ctx.ir_gen->getInt32(0);
            }
            return ctx.ir_gen->wrap(SerializeImpl::deserialize(ctx, src, innerType));
        }

        // Validate type
        if (!SerializeImpl::isSerializable(ctx, typeName)) {
            LOG_ERROR(ctx.fmtLoc() + "sys.deserialize: type '" + typeName + "' is not serialisable");
            return ctx.ir_gen->getInt32(0);
        }

        return ctx.ir_gen->wrap(SerializeImpl::deserialize(ctx, src, typeName));
    } else {
        // No other case.
    }

    return ctx.ir_gen->getInt32(0);
}

// ---------------------------------------------------------------------------
// sys.bundle helpers (file-scope, not members)
// ---------------------------------------------------------------------------
namespace {

// DFS post-order: dependencies are inserted before the node that references them.
// spec/65 F65-38: for an EXPORTED symbol a bundle carries the signature, not the
// body.  If it takes the body along (as for every other called function, spec/29_2 §16),
// the script gets a COPY and runs it with the session's level — the
// access check would then have nothing left to deny and would only look like protection.
//
// The generated form is `extern: "C"`, because that is exactly what the admission from F65-13 is the gate for:
// the name must be in the export table, otherwise the restricted session rejects it.
// The host registered the address via `sys.export_symbol` (F65-37).
static std::string exportedDeclYaml(const std::string& name,
                                    const CompilerContext::FunctionInfo& fi) {
    std::string out = "- extern: \"C\"\n  defs:\n    - def:\n        name: " + name + "\n";
    out += "        args: [";
    for (size_t i = 0; i < fi.argTypeNames.size(); ++i) {
        if (i != 0) { out += ", "; }
        const std::string an = (i < fi.argNames.size() && !fi.argNames[i].empty())
                                   ? fi.argNames[i]
                                   : ("arg" + std::to_string(i));
        out += "[" + an + ", " + fi.argTypeNames[i] + "]";
    }
    out += "]\n";
    if (!fi.returnTypeName.empty() && fi.returnTypeName != "void") {
        out += "        return: " + fi.returnTypeName + "\n";
    }
    return out;
}

static void dfsCollect(CompilerContext& ctx,
                       const std::string& name,
                       std::set<std::string>& visited,
                       std::vector<std::string>& result,
                       std::set<std::string>* missing = nullptr,
                       std::vector<std::string>* funcNames = nullptr) {
    if (!visited.insert(name).second) { return; }

    if (ctx.functions.count(name) != 0) {
        auto& fi = ctx.functions[name];
        for (auto& dep : fi.referencedTypes) { dfsCollect(ctx, dep, visited, result, missing, funcNames); }
        // spec/29_2 §16: follow called functions too — otherwise the
        // bundle is incomplete and that only shows up at the receiver.
        // A copy, because dfsCollect can modify ctx.functions.
        std::set<std::string> callees = fi.referencedFuncs;
        for (auto& dep : callees) {
            // F65-38: exported symbol -> signature instead of body, and do NOT descend.
            // The criterion is the `level:` on the `def` — NOT the export table: `sys.bundle`
            // runs at COMPILE TIME, `sys.export_symbol` at runtime; the table is
            // still empty here.  A `def` with a level belongs to the offered surface.
            if (ctx.functions.count(dep) != 0 &&
                ctx.functions[dep].clearance_level != aiml::clearance::kAbsent) {

                if (visited.insert(dep).second) {
                    result.push_back(exportedDeclYaml(dep, ctx.functions[dep]));
                    if (funcNames != nullptr) { funcNames->push_back(dep); }
                }
                continue;
            }
            dfsCollect(ctx, dep, visited, result, missing, funcNames);
        }
        // spec/29_2 §22: follow the GLOBALS used as well.  Without that the
        // receiver reports "Undefined variable" as soon as a bundled
        // function touches a global variable — measured with a
        // controller helper function that keeps a counter.
        std::set<std::string> globals = fi.referencedGlobals;
        for (const auto& gname : globals) {
            if (!visited.insert("global:" + gname).second) { continue; }
            auto git = ctx.globalSources.find(gname);
            if (git != ctx.globalSources.end()) { result.push_back(git->second); }
            else if (missing != nullptr) { missing->insert(gname); } else {
                // No other case.
            }
        }
        if (funcNames != nullptr) { funcNames->push_back(name); }
        if (!fi.sourceYaml.empty()) { result.push_back(fi.sourceYaml); }
        // spec/29_2 §18: a called function WITHOUT stored source cannot
        // be bundled along — the receiver would get "Unknown
        // function".  This is the only point at which that is still visible at
        // BUILD TIME.
        else if (missing != nullptr) { missing->insert(name); } else {
            // No other case.
        }
    } else if (ctx.classes.count(name) != 0) {
        auto& ci = ctx.classes[name];
        if (!ci.isBuiltin) {
            for (auto& dep : ci.referencedTypes) { dfsCollect(ctx, dep, visited, result); }
            // Also pull in types used inside method bodies (tracked via bundleTrackingTarget)
            for (const auto& mname : ci.methodNames) {
                if (ctx.functions.count(mname) != 0) {
                    for (auto& dep : ctx.functions[mname].referencedTypes) {
                        dfsCollect(ctx, dep, visited, result);
                    }
                }
            }
            if (!ci.sourceYaml.empty()) { result.push_back(ci.sourceYaml); }
        }
    } else if (ctx.enumSources.count(name) != 0) {
        result.push_back(ctx.enumSources[name]);
    } else if (ctx.interfaceSources.count(name) != 0) {
        result.push_back(ctx.interfaceSources[name]);
    } else {
        // No other case.
    }
}

// Transitively collect YAML source strings for rootName.
// Dependencies come before the root in the result vector (post-order DFS).
static std::vector<std::string> collectCodeChunks(CompilerContext& ctx,
                                                   const std::string& rootName,
                                                   std::set<std::string>* missing = nullptr,
                                                   std::vector<std::string>* funcNames = nullptr) {
    std::set<std::string>    visited;
    std::vector<std::string> result;
    dfsCollect(ctx, rootName, visited, result, missing, funcNames);
    return result;
}

// spec/62 §10.2 / F62-102: the purity check.  It runs at BUNDLING time,
// because that is the place where the compiler has the body in hand —
// `set_cache(CacheClass.pure)` is only fixed at runtime (§13.5d).
static void checkBundlePurity(CompilerContext& ctx, AIML::AST::CallExpr* call,
                              const std::string& selector,
                              const std::vector<std::string>& funcNames,
                              bool assertPure) {
    for (const auto& fname : funcNames) {
        auto it = ctx.functions.find(fname);
        if (it == ctx.functions.end()) { continue; }
        for (const auto& use : it->second.referencedBuiltins) {
            std::string what = use.ns + "." + use.fn;
            std::string where = use.loc.empty() ? ctx.fmtLoc(call->sourceNode) : use.loc;
            switch (aiml::classifyCall(use.ns, use.fn, use.firstArgIsLiteral, use.firstArgLiteral)) {
                case aiml::PurityVerdict::Allowed:
                    break;
                case aiml::PurityVerdict::NeedsAssert:
                    // F62-22: the one permitted impure thing — but only with a
                    // signature.  The compiler cannot see into a program,
                    // so a human has to vouch for it.
                    if (!assertPure)
                        LOG_ERROR(where + "sys.bundle('" + selector + "', pure: true): '" +
                                  what + "' in a pure body requires assert_pure: true " +
                                  "(spec/62 F62-22) — nobody can see into a program.");
                    break;
                case aiml::PurityVerdict::IoConstOutside:
                    // F62-19: a constant absolute path makes the result
                    // host-dependent, and that is statically decidable.
                    LOG_ERROR(where + "sys.bundle('" + selector + "', pure: true): '" +
                              what + "' on the fixed path '" + use.firstArgLiteral +
                              "' outside the workspace (spec/62 F62-19).");
                    break;
                case aiml::PurityVerdict::IoComputed:
                    // F62-20: NOT decidable — hence a warning.  Claiming
                    // anything else would be dishonest.
                    LOG_WARNING(where + "sys.bundle('" + selector + "', pure: true): '" +
                                what + "' with a computed path — not statically decidable " +
                                "whether it lies in the workspace (spec/62 F62-20).");
                    break;
                case aiml::PurityVerdict::Impure:
                    LOG_ERROR(where + "sys.bundle('" + selector + "', pure: true): '" +
                              what + "' is impure (spec/62 F62-18) — an unclassified " +
                              "builtin counts as impure as well.");
                    break;
            }
        }
    }
}

// spec/29_2 §18: completeness check.  A bundle that lacks a called
// function otherwise only shows up at the RECEIVER ("Unknown function"),
// after it has already gone over the wire.  This is the last point at which
// the author finds out — and `--check` collects the warning (spec/49).
static void warnIfIncomplete(CompilerContext& ctx, AIML::AST::CallExpr* call,
                             const std::string& selector,
                             const std::set<std::string>& missing) {
    if (missing.empty()) { return; }
    std::string names;
    for (const auto& m : missing) { names += " "; names += m; }
    LOG_WARNING(ctx.fmtLoc(call->sourceNode) + "sys.bundle('" + selector +
                "'): incomplete — called function(s) without stored source:" +
                names + ".  The receiver reports 'Unknown function' for them.");
}

// FNV-1a 32-bit hash, returned as 8-char hex string.
static std::string fnv1a_hex(const std::string& s) {
    uint32_t h = 2166136261U;
    for (unsigned char c : s) { h ^= c; h *= 16777619U; }
    std::array<char, 9> buf{};
    aiml::rt::text_write(buf.data(), sizeof(buf), "%08x", h);
    return std::string(buf.data());
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// sys.bundle intercept
// ---------------------------------------------------------------------------
IRValue* Compiler::visitSysBundleCall(CallExpr* call) {
    if (call->args.empty()) {
        LOG_ERROR(ctx.fmtLoc() + "sys.bundle: requires 1 argument (function name or instance)");
        return ctx.ir_gen->getInt32(0);
    }

    llvm::Type* i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* const sz  = ctx.getSizeType();

    // Helper: malloc a new empty GenericList, init it, return raw i8*
    llvm::StructType* listTy  = ListImpl::getListStructType(ctx);
    llvm::DataLayout  dl(ctx.module().getDataLayout());
    uint64_t          listBytes = dl.getTypeAllocSize(listTy);
    llvm::Function*   mallocFn  = ctx.getFunction("malloc", i8p, {sz});

    auto makeEmptyList = [&]() -> llvm::Value* {
        llvm::Value* mem = ctx.builder.CreateCall(mallocFn,
            {ctx.builder.getInt64(listBytes)}, "bl_mem");
        llvm::Value* lp = ctx.builder.CreateBitCast(mem, listTy->getPointerTo(), "bl_ptr");
        ListImpl::initList(ctx, lp, i8p, 4);
        return mem; // returned as i8*
    };

    // ── Case 1: string literal → function/class bundle ─────────────────────
    if (auto* const lit = dynamic_cast<LiteralExpr*>(call->args[0].get()); lit != nullptr) {
        std::string selector = lit->value;
        std::set<std::string> missing;
        std::vector<std::string> bundledFuncs;
        std::vector<std::string> chunks = collectCodeChunks(ctx, selector, &missing, &bundledFuncs);
        warnIfIncomplete(ctx, call, selector, missing);

        // spec/62 §13.5d: `pure: true` triggers the checks from §10.2.
        // Without it nobody checks anything — then `cache: pure` is a
        // claim without backing (F62-103 turns that into a runtime warning).
        {
            bool wantPure = false;
            bool assertPure = false;
            if (call->args.size() >= 2) {
                if (auto* const opts = dynamic_cast<DictLiteralExpr*>(call->args[1].get()); opts != nullptr) {
                    auto pit = opts->entries.find("pure");
                    if (pit != opts->entries.end() && pit->second == "true") { wantPure = true; }
                    auto ait = opts->entries.find("assert_pure");
                    if (ait != opts->entries.end() && ait->second == "true") { assertPure = true; }
                }
            }
            if (wantPure) {
                checkBundlePurity(ctx, call, selector, bundledFuncs, assertPure);
                // F62-103: note THAT it was checked — otherwise the runtime warns
                // about an unproven claim with `cache: pure`.
                llvm::Value* const pureId = ctx.builder.CreateGlobalString(fnv1a_hex(
                    [&]{ std::string all; for (auto& c : chunks) { all += c; } return all; }()), "b_pid");
                static_cast<void>(ctx.builder.CreateCall(ctx.getFunction("aiml_code_mark_pure",
                    llvm::Type::getVoidTy(ctx.context),
                    {ctx.builder.getInt8Ty()->getPointerTo()}), {pureId}));
            }
        }

        if (chunks.empty()) {
            LOG_ERROR(ctx.fmtLoc() + "sys.bundle: no YAML source found for '" + selector + "'");
            return ctx.ir_gen->getInt32(0);
        }

        // id = FNV-1a of all chunks joined
        std::string allChunks;
        for (auto& c : chunks) { allChunks += c; }
        llvm::Value* const idVal = ctx.builder.CreateGlobalString(fnv1a_hex(allChunks), "b_id");

        // code_chunks list: push each YAML chunk
        llvm::Value* const ccMem  = makeEmptyList();
        llvm::Value* const ccList = ctx.builder.CreateBitCast(ccMem, listTy->getPointerTo(), "b_ccl");
        for (auto& chunk : chunks) {
            llvm::Value* const s = ctx.builder.CreateGlobalString(chunk, "b_chunk");
            ListImpl::push(ctx, ccList, s);
        }

        // data_chunks: empty
        llvm::Value* const dcMem = makeEmptyList();

        llvm::Value* const startCall = ctx.builder.CreateGlobalString(
            "{\"call\":[\"" + selector + "\"]}", "b_sc");

        // Check for options argument: sys.bundle("fn", {context: true})
        int8_t newCtxVal = 0;
        if (call->args.size() >= 2) {
            if (auto* const dict = dynamic_cast<DictLiteralExpr*>(call->args[1].get()); dict != nullptr) {
                auto it = dict->entries.find("context");
                if (it != dict->entries.end() && it->second == "true") {
                    newCtxVal = 1;
                }
            }
        }
        llvm::Value* const newCtxF = ctx.builder.getInt8(newCtxVal);
        return ctx.ir_gen->wrap(CodeImpl::create(ctx, idVal, startCall, ccMem, dcMem, newCtxF));
    }

    // ── Case 2: variable → instance bundle ─────────────────────────────────
    if (auto* const var = dynamic_cast<VariableExpr*>(call->args[0].get()); var != nullptr) {
        Symbol* const sym = resolveVariable(var->name);
        if (sym == nullptr) {
            LOG_ERROR(ctx.fmtLoc() + "sys.bundle: unknown variable '" + var->name + "'");
            return ctx.ir_gen->getInt32(0);
        }
        std::string typeName = sym->typeName;

        std::set<std::string> missing;
        std::vector<std::string> chunks = collectCodeChunks(ctx, typeName, &missing);
        warnIfIncomplete(ctx, call, typeName, missing);
        if (chunks.empty()) {
            LOG_ERROR(ctx.fmtLoc() + "sys.bundle: no YAML source found for type '" + typeName + "'");
            return ctx.ir_gen->getInt32(0);
        }

        // code_chunks list
        llvm::Value* const ccMem  = makeEmptyList();
        llvm::Value* const ccList = ctx.builder.CreateBitCast(ccMem, listTy->getPointerTo(), "bi_ccl");
        for (auto& chunk : chunks) {
            llvm::Value* const s = ctx.builder.CreateGlobalString(chunk, "bi_chunk");
            ListImpl::push(ctx, ccList, s);
        }

        // id
        std::string allChunks;
        for (auto& c : chunks) { allChunks += c; }
        llvm::Value* const idVal = ctx.builder.CreateGlobalString(fnv1a_hex(allChunks), "bi_id");

        // Serialize the instance to JSON at runtime
        IRValue* const baseAlloca = (sym->ir_alloca_inst != nullptr)
            ? sym->ir_alloca_inst : ctx.ir_gen->wrap(sym->alloca_inst);
        llvm::Value* const rawAlloca = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(baseAlloca));
        llvm::Value* const jsonStr   = SerializeImpl::serialize(ctx, rawAlloca, typeName);

        // Build data chunk: "- decl: [_v, <T>]\n- set: [_v, {call:[sys.deserialize,'<json>','<T>']}]\n"
        // prefix + jsonStr + suffix are concatenated at runtime
        std::string prefix = "- decl: [_v, " + typeName + "]\n"
                             "- set: [_v, {call:[sys.deserialize,'";
        std::string suffix = "','" + typeName + "']}]\n";

        llvm::Value* const prefixVal = ctx.builder.CreateGlobalString(prefix, "bi_pfx");
        llvm::Value* const suffixVal = ctx.builder.CreateGlobalString(suffix, "bi_sfx");
        llvm::Value* const part1     = StringUtils::concat(ctx, prefixVal, jsonStr);
        llvm::Value* const dataChunk = StringUtils::concat(ctx, part1, suffixVal);

        // data_chunks list: push the single data chunk
        llvm::Value* const dcMem  = makeEmptyList();
        llvm::Value* const dcList = ctx.builder.CreateBitCast(dcMem, listTy->getPointerTo(), "bi_dcl");
        ListImpl::push(ctx, dcList, dataChunk);

        llvm::Value* const startCall = ctx.builder.CreateGlobalString("", "bi_sc");

        llvm::Value* const newCtxI = ctx.builder.getInt8(0); // default: shared context
        return ctx.ir_gen->wrap(CodeImpl::create(ctx, idVal, startCall, ccMem, dcMem, newCtxI));
    }

    LOG_ERROR(ctx.fmtLoc() + "sys.bundle: argument must be a string literal (function name) or a variable (instance)");
    return ctx.ir_gen->getInt32(0);
}

// ---------------------------------------------------------------------------
// sys.exec intercept
// ---------------------------------------------------------------------------
IRValue* Compiler::visitSysExecCall(CallExpr* call) {
    if (call->args.empty()) {
        LOG_ERROR(ctx.fmtLoc() + "sys.exec: requires exactly 1 argument (Code object)");
        return ctx.ir_gen->getInt32(-2);
    }

    // Validate arg type: must be a Code variable
    if (auto* const var = dynamic_cast<VariableExpr*>(call->args[0].get()); var != nullptr) {
        Symbol* const sym = resolveVariable(var->name);
        if (sym == nullptr || sym->typeName != "Code") {
            LOG_ERROR(ctx.fmtLoc() + "sys.exec: argument must be a Code variable (got: " +
                      (sym != nullptr ? sym->typeName : "unknown") + ")");
            return ctx.ir_gen->getInt32(-1);
        }
    }

    // Evaluate the Code argument (load the i8* pointer from alloca)
    IRValue* const codeVal = visitExpression(call->args[0].get());
    if (codeVal == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "sys.exec: failed to evaluate Code argument");
        return ctx.ir_gen->getInt32(-1);
    }

    // Emit call to __aiml_code_exec(i8*) → i32 via CodeImpl::exec
    llvm::Value* const codePtr = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(codeVal));

    // spec/65 F65-36: the optional arguments 2..4 are this session's POLICY, in
    // the order of the F65-26 table: clearance, create_level, replace_level.  It belongs
    // to the execution, not to the bundle — the same code must be able to run for two users with
    // different rights.  Missing trailing values are 0, i.e. NOBODY
    // (F65-22): whoever says nothing may write nothing.  Each is an ordinary
    // expression, because a console forms the policy per user at runtime.
    if (call->args.size() >= 2) {
        if (call->args.size() > 4) {
            LOG_ERROR(ctx.fmtLoc() + "sys.exec: at most (pkg, clearance, create_level, replace_level) — "
                      "spec/65 F65-26/F65-36");
            return ctx.ir_gen->getInt32(-1);
        }
        llvm::Type* const i32t = ctx.builder.getInt32Ty();
        static std::array<const char*, 3> kWhich = { "clearance", "create_level", "replace_level" };
        std::array<llvm::Value*, 3> pol = { nullptr, nullptr, nullptr };
        for (size_t i = 1; i < call->args.size(); ++i) {
            IRValue* const v = visitExpression(call->args[i].get());
            if (v == nullptr) {
                LOG_ERROR(std::string("sys.exec: Argument `") + kWhich[i - 1] +
                          "` cannot be evaluated — spec/65 F65-36");
                return ctx.ir_gen->getInt32(-1);
            }
            llvm::Value* iv = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v));
            if (iv->getType()->isIntegerTy() && !iv->getType()->isIntegerTy(32)) {
                iv = ctx.builder.CreateIntCast(iv, i32t, true);
            }
            pol[i - 1] = iv;
        }
        for (int32_t i = 0; i < 3; ++i) {
            if (pol[i] == nullptr) { pol[i] = ctx.builder.getInt32(0); }
        }
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Function* const fn = ctx.getFunction("aiml_exec_code_policy", i32t,
                                             {i8p, i32t, i32t, i32t});
        llvm::Value* const cp = ctx.builder.CreateBitCast(codePtr, i8p);
        return ctx.ir_gen->wrap(
            ctx.builder.CreateCall(fn, {cp, pol[0], pol[1], pol[2]}, "code_exec_pol"));
    }
    return ctx.ir_gen->wrap(CodeImpl::exec(ctx, codePtr));
}

// ─────────────────────────────────────────────────────────────────────────────
// sys.arg_dump(struct_var) — parse argv into struct fields
//
// Syntax:  - call: [sys.arg_dump, cfg]
//   where cfg is a variable of a user-defined model/class type.
//
// Flag-to-field mapping:
//   --field-name  or  --field_name  →  field "field_name"
//   -flag         →  field "flag"
//   a field with a spec/15 alias is set by the alias (normalised: dry-run -> dry_run)
//   bool fields are switches; every other field needs a well-formed value in its range
//   Unknown flags, missing or malformed values → print error + exit(1)   (spec/23 F23-61..63)
// ─────────────────────────────────────────────────────────────────────────────
IRValue* Compiler::visitSysArgDumpCall(CallExpr* call) {
    using namespace llvm;

    if (call->args.empty()) {
        LOG_ERROR(ctx.fmtLoc() + "sys.arg_dump: requires exactly 1 argument (struct variable)");
        return ctx.ir_gen->getInt32(0);
    }

    // arg[0] must be a variable of a struct type
    auto* const varExpr = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get());
    if (varExpr == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "sys.arg_dump: argument must be a struct variable");
        return ctx.ir_gen->getInt32(0);
    }

    Symbol* const sym = resolveVariable(varExpr->name);
    if (sym == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "sys.arg_dump: variable '" + varExpr->name + "' not found");
        return ctx.ir_gen->getInt32(0);
    }

    const std::string& typeName = sym->typeName;
    if (ctx.classes.count(typeName) == 0 || ctx.classes[typeName].type == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "sys.arg_dump: '" + typeName + "' is not a known struct type");
        return ctx.ir_gen->getInt32(0);
    }

    auto& ci = ctx.classes[typeName];
    // Collect fields sorted by index
    std::vector<std::pair<std::string, CompilerContext::StructMember>> sortedFields;
    for (auto& [fname, fmem] : ci.members) {
        sortedFields.push_back({fname, fmem});
    }
    std::sort(sortedFields.begin(), sortedFields.end(),
              [](auto& a, auto& b){ return a.second.index < b.second.index; });

    const int32_t numFields = static_cast<int>(sortedFields.size());
    if (numFields == 0) { return ctx.ir_gen->getInt32(0); }

    // Compute byte offsets via DataLayout
    const auto& dl = ctx.module().getDataLayout();
    const auto* const sl = dl.getStructLayout(ci.type);

    // flag name -> the field that already claimed it, to reject a collision (F23-63)
    std::map<std::string, std::string> flagNames;

    // Field codes of arg_dump_runtime.h — each type into its own width (F23-61).
    const bool listHandles = ctx.memV3;
    auto typeCode = [listHandles](const std::string& tn) -> int {
        if (tn == "bool") { return ARG_BOOL; }
        if (tn == "i8") { return ARG_I8; }
        if (tn == "i16") { return ARG_I16; }
        if (tn == "i32") { return ARG_I32; }
        if (tn == "i64") { return ARG_I64; }
        if (tn == "u8") { return ARG_U8; }
        if (tn == "u16") { return ARG_U16; }
        if (tn == "u32") { return ARG_U32; }
        if (tn == "u64") { return ARG_U64; }
        if (tn == "f32") { return ARG_F32; }
        if (tn == "f64") { return ARG_F64; }
        if (tn == "string") { return ARG_STRING; }
        if (tn == "list<string>") { return listHandles ? ARG_LIST_HANDLE : ARG_LIST_INLINE; }
        return ARG_SKIP;
    };

    Type* const i8p  = ctx.builder.getInt8Ty()->getPointerTo();
    Type* const i8pp = i8p->getPointerTo();
    Type* const i32Ty = ctx.builder.getInt32Ty();

    // Build parallel arrays on the stack:
    //   names[N]   = i8** (array of string pointers)
    //   types[N]   = i32* (array of type codes)
    //   offsets[N] = i32* (array of byte offsets)
    ArrayType* const ptrArrTy = ArrayType::get(i8p, numFields);
    ArrayType* const i32ArrTy = ArrayType::get(i32Ty, numFields);

    AllocaInst* const namesArr   = ctx.createEntryAlloca(ptrArrTy, "argdump_names");
    AllocaInst* const realArr    = ctx.createEntryAlloca(ptrArrTy, "argdump_real_names");
    AllocaInst* const typesArr   = ctx.createEntryAlloca(i32ArrTy, "argdump_types");
    AllocaInst* const offsetsArr = ctx.createEntryAlloca(i32ArrTy, "argdump_offsets");

    for (int32_t fi = 0; fi < numFields; fi++) {
        auto& [fname, fmem] = sortedFields[fi];
        const uint64_t byteOffset = sl->getElementOffset(fmem.index);
        const int32_t tc = typeCode(fmem.typeName);

        Value* const namePtr   = ctx.builder.CreateConstGEP2_32(ptrArrTy, namesArr,   0, fi);
        Value* const realPtr   = ctx.builder.CreateConstGEP2_32(ptrArrTy, realArr,    0, fi);
        Value* const typePtr   = ctx.builder.CreateConstGEP2_32(i32ArrTy, typesArr,   0, fi);
        Value* const offsetPtr = ctx.builder.CreateConstGEP2_32(i32ArrTy, offsetsArr, 0, fi);

        // spec/15 F15-9: the alias is the external name, the flag the user types (as in
        // sys.deserialize) — `[ident, string, "", { alias: "id" }]` is set by `--id`.  It is
        // normalised like a typed flag (`dry-run` -> `dry_run`).  The collector is found by its
        // REAL name `positional`; its alias, if any, plays no part (F23-63).
        std::string flagName = fname;
        // F23-64: the collector `given` (real name, list<string>) is never a flag; an alias
        // on it plays no part, like on `positional`.
        if (!fmem.alias.empty() && fname != "positional" && fname != "given") {
            const std::string& al = fmem.alias;
            bool usable = !al.empty() && (aiml::ascii_isalpha(static_cast<unsigned char>(al[0])) != 0 || al[0] == '_');
            for (char ch : al) {
                if (!(aiml::ascii_isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_' || ch == '-')) { usable = false; }
            }
            // `given` is reserved for the same reason as `positional` (F23-64): the runtime
            // finds that collector by its real name and `--given` is not a flag, so an alias
            // claiming the name would make `--given` mean something else.
            if (!usable || al == "positional" || al == "given") {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "sys.arg_dump: alias '" + al + "' of field '" +
                          fname + "' in '" + typeName + "' cannot be a flag name (a letter or '_', then "
                          "letters, digits, '_' or '-'; not the reserved 'positional' or 'given') (spec/23 F23-63)");
                return ctx.ir_gen->getInt32(0);
            }
            flagName = al;
            for (char& ch : flagName) { if (ch == '-') { ch = '_'; } }
        }
        // Two fields must not answer to the same flag.  The runtime takes the FIRST match, so a
        // collision silently set the wrong field: `[ident, string, "", { alias: "mode" }]` next to
        // a real `mode` made `--mode` write `ident`.  Name it here instead (F23-63).
        {
            auto seen = flagNames.find(flagName);
            if (seen != flagNames.end() && tc != ARG_SKIP) {
                LOG_ERROR(ctx.fmtLoc(call->sourceNode) + "sys.arg_dump: fields '" + seen->second +
                          "' and '" + fname + "' of '" + typeName + "' are both set by '--" + flagName +
                          "' — an alias must not collide with another field's name or alias (spec/23 F23-63)");
                return ctx.ir_gen->getInt32(0);
            }
            if (tc != ARG_SKIP) { flagNames.emplace(flagName, fname); }
        }
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateGlobalString(flagName), namePtr));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.CreateGlobalString(fname), realPtr));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(tc), typePtr));
        static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(static_cast<int>(byteOffset)), offsetPtr));
    }

    // Get struct alloca (the variable's storage)
    Value* const structAlloca = static_cast<Value*>(ctx.ir_gen->unwrap(sym->ir_alloca_inst));

    // Load __argc and __argv globals
    GlobalVariable* const argcVar = ctx.module().getGlobalVariable("__argc", true);
    GlobalVariable* const argvVar = ctx.module().getGlobalVariable("__argv", true);
    if (argcVar == nullptr || argvVar == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "sys.arg_dump: __argc/__argv globals not found (is this a JIT context?)");
        return ctx.ir_gen->getInt32(0);
    }
    Value* const argcVal = ctx.builder.CreateLoad(i32Ty, argcVar, "argc");
    Value* const argvVal = ctx.builder.CreateLoad(i8pp,  argvVar, "argv");

    // Get element pointers (decay arrays to pointers)
    Value* const namesPtr   = ctx.builder.CreateConstGEP2_32(ptrArrTy, namesArr,   0, 0);
    Value* const realPtr0   = ctx.builder.CreateConstGEP2_32(ptrArrTy, realArr,    0, 0);
    Value* const typesPtr   = ctx.builder.CreateConstGEP2_32(i32ArrTy, typesArr,   0, 0);
    Value* const offsetsPtr = ctx.builder.CreateConstGEP2_32(i32ArrTy, offsetsArr, 0, 0);
    Value* const structName = ctx.builder.CreateGlobalString(typeName);

    // Declare aiml_arg_dump_impl2 (with the real field names, F23-64) if not yet in module
    Function* implFn = ctx.module().getFunction("aiml_arg_dump_impl2");
    if (implFn == nullptr) {
        FunctionType* const ft = FunctionType::get(
            ctx.builder.getVoidTy(),
            {i8p, i8pp, i32Ty->getPointerTo(), i32Ty->getPointerTo(),
             i32Ty, i8p, i32Ty, i8pp, i8pp},
            false);
        implFn = Function::Create(ft, Function::ExternalLinkage, "aiml_arg_dump_impl2", ctx.module());
    }

    // Cast struct alloca to i8*
    Value* const structPtr = ctx.builder.CreateBitCast(structAlloca, i8p);

    static_cast<void>(ctx.builder.CreateCall(implFn, {
        structPtr, namesPtr, typesPtr, offsetsPtr,
        ctx.builder.getInt32(numFields),
        structName,
        argcVal, argvVal, realPtr0
    }));

    return ctx.ir_gen->getInt32(0);
}

// ─────────────────────────────────────────────────────────────────────────────
// db.run_system — ECS intersection loop
//
// Syntax: - call: [db.run_system, system_fn, store1, store2, ...]
//
// The compiler:
//   1. Extracts fn name from arg[0] (VariableExpr)
//   2. Looks up the LLVM function, checks if first param is i32 (eid)
//   3. For each store arg, resolves the store pointer
//   4. Generates a loop over slot 1..max_total, calling fn for every slot
//      that is active in ALL stores simultaneously.
// ─────────────────────────────────────────────────────────────────────────────
IRValue* Compiler::visitDbRunSystem(CallExpr* call) {
    if (call->args.empty()) {
        LOG_ERROR(ctx.fmtLoc() + "db.run_system: requires at least one argument (function name)");
        return ctx.ir_gen->getInt32(0);
    }

    // arg[0] must be the system function name (VariableExpr)
    std::string fnName;
    if (auto* const v = dynamic_cast<AIML::AST::VariableExpr*>(call->args[0].get()); v != nullptr) {
        fnName = v->name;
    }
    else {
        LOG_ERROR(ctx.fmtLoc() + "db.run_system: first arg must be a function name");
        return ctx.ir_gen->getInt32(0);
    }

    llvm::Function* const sysFn = ctx.module().getFunction(fnName);
    if (sysFn == nullptr) {
        LOG_ERROR(ctx.fmtLoc() + "db.run_system: function '" + fnName + "' not found in module");
        return ctx.ir_gen->getInt32(0);
    }

    // Does the fn start with an eid (i32) parameter?
    llvm::FunctionType* const fnTy = sysFn->getFunctionType();
    const bool hasEid = (fnTy->getNumParams() > 0 &&
                   fnTy->getParamType(0)->isIntegerTy(32));

    const int32_t numStoreArgs = static_cast<int>(call->args.size()) - 1;
    if (numStoreArgs < 1) {
        LOG_ERROR(ctx.fmtLoc() + "db.run_system: need at least one store argument");
        return ctx.ir_gen->getInt32(0);
    }

    llvm::Type* const i8p  = llvm::PointerType::getUnqual(ctx.context);
    llvm::Type* const i32t = ctx.builder.getInt32Ty();

    // Resolve store pointers (load from variable alloca)
    std::vector<llvm::Value*> storePtrs;
    for (int32_t i = 1; i < static_cast<int>(call->args.size()); i++) {
        if (auto* const varE = dynamic_cast<AIML::AST::VariableExpr*>(call->args[i].get()); varE != nullptr) {
            Symbol* const sym = resolveVariable(varE->name);
            if (sym != nullptr) {
                llvm::Value* const alloca = (sym->alloca_inst != nullptr)
                    ? static_cast<llvm::Value*>(sym->alloca_inst)
                    : static_cast<llvm::Value*>(ctx.ir_gen->unwrap(sym->ir_alloca_inst));
                storePtrs.push_back(ctx.builder.CreateLoad(i8p, alloca, varE->name + "_sptr"));
                continue;
            }
        }
        IRValue* const v = visitExpression(call->args[i].get());
        if (v == nullptr) { return ctx.ir_gen->getInt32(0); }
        storePtrs.push_back(static_cast<llvm::Value*>(ctx.ir_gen->unwrap(v)));
    }

    // Declare runtime helpers
    llvm::Function* const totalFn    = ctx.getFunction("aiml_db_store_total",     i32t, {i8p});
    llvm::Function* const isActiveFn = ctx.getFunction("aiml_db_store_is_active", i32t, {i8p, i32t});
    llvm::Function* const getPtrFn   = ctx.getFunction("aiml_db_store_get_ptr",   i8p,  {i8p, i32t});

    // Compute max total across stores (loop bound)
    llvm::Value* maxTotal = ctx.builder.getInt32(0);
    for (auto* sp : storePtrs) {
        llvm::Value* const t   = ctx.builder.CreateCall(totalFn, {sp}, "st_total");
        llvm::Value* const cmp = ctx.builder.CreateICmpSGT(t, maxTotal, "is_bigger");
        maxTotal = ctx.builder.CreateSelect(cmp, t, maxTotal, "max_total");
    }

    // Alloca for loop counter (1-based slot index)
    llvm::AllocaInst* const eidAlloca = ctx.createEntryAlloca(i32t, "rs_eid");
    static_cast<void>(ctx.builder.CreateStore(ctx.builder.getInt32(1), eidAlloca));
    llvm::AllocaInst* const maxAlloca = ctx.createEntryAlloca(i32t, "rs_max");
    static_cast<void>(ctx.builder.CreateStore(maxTotal, maxAlloca));

    // Basic blocks
    llvm::Function* const parentFn   = ctx.builder.GetInsertBlock()->getParent();
    llvm::BasicBlock* const hdrBB    = llvm::BasicBlock::Create(ctx.context, "rs_hdr",  parentFn);
    llvm::BasicBlock* const checkBB  = llvm::BasicBlock::Create(ctx.context, "rs_chk",  parentFn);
    llvm::BasicBlock* const callBB   = llvm::BasicBlock::Create(ctx.context, "rs_call", parentFn);
    llvm::BasicBlock* const nextBB   = llvm::BasicBlock::Create(ctx.context, "rs_next", parentFn);
    llvm::BasicBlock* const exitBB   = llvm::BasicBlock::Create(ctx.context, "rs_exit", parentFn);

    static_cast<void>(ctx.builder.CreateBr(hdrBB));

    // rs_hdr: eid <= max?
    ctx.builder.SetInsertPoint(hdrBB);
    {
        llvm::Value* const eid = ctx.builder.CreateLoad(i32t, eidAlloca, "eid");
        llvm::Value* const mx  = ctx.builder.CreateLoad(i32t, maxAlloca,  "mx");
        llvm::Value* const ok  = ctx.builder.CreateICmpSLE(eid, mx, "in_range");
        static_cast<void>(ctx.builder.CreateCondBr(ok, checkBB, exitBB));
    }

    // rs_chk: all stores active at eid?
    ctx.builder.SetInsertPoint(checkBB);
    {
        llvm::Value* const eid = ctx.builder.CreateLoad(i32t, eidAlloca, "eid");
        llvm::Value* allOk = ctx.builder.getInt32(1);
        for (auto* sp : storePtrs) {
            llvm::Value* const a = ctx.builder.CreateCall(isActiveFn, {sp, eid}, "active");
            allOk = ctx.builder.CreateAnd(allOk, a, "all_ok");
        }
        llvm::Value* const allBool = ctx.builder.CreateICmpNE(allOk, ctx.builder.getInt32(0), "all_bool");
        static_cast<void>(ctx.builder.CreateCondBr(allBool, callBB, nextBB));
    }

    // rs_call: get component ptrs, call system fn
    ctx.builder.SetInsertPoint(callBB);
    {
        llvm::Value* const eid = ctx.builder.CreateLoad(i32t, eidAlloca, "eid");
        std::vector<llvm::Value*> fnArgs;
        if (hasEid) { fnArgs.push_back(eid); }
        // Only pass as many component ptrs as the function actually expects.
        // Extra stores may be used only for intersection (filtering), not passed as args.
        const size_t numCompParams = fnTy->getNumParams() - (hasEid ? 1 : 0);
        for (size_t j = 0; j < storePtrs.size() && j < numCompParams; j++) {
            llvm::Value* const ptr = ctx.builder.CreateCall(getPtrFn, {storePtrs[j], eid}, "comp_ptr");
            fnArgs.push_back(ptr);
        }
        static_cast<void>(ctx.builder.CreateCall(sysFn, fnArgs));
        static_cast<void>(ctx.builder.CreateBr(nextBB));
    }

    // rs_next: eid++
    ctx.builder.SetInsertPoint(nextBB);
    {
        llvm::Value* const eid  = ctx.builder.CreateLoad(i32t, eidAlloca, "eid");
        llvm::Value* const next = ctx.builder.CreateAdd(eid, ctx.builder.getInt32(1), "eid_next");
        static_cast<void>(ctx.builder.CreateStore(next, eidAlloca));
        static_cast<void>(ctx.builder.CreateBr(hdrBB));
    }

    // rs_exit: continue after loop
    ctx.builder.SetInsertPoint(exitBB);
    return nullptr;
}

// ── sys.code_from (spec/29_2 §13) ─────────────────────────────────────────────
// Counterpart to pkg.toString(): builds a code object again from aiml source text,
// so that a bundle can travel over a connection.  The options deliberately mirror
// sys.bundle — `context: true` is the only one that runs in an
// AOT binary (spec/29_2 §11).
IRValue* Compiler::visitSysCodeFromCall(CallExpr* call) {
    IRValue* ret_val{};
    if (call->args.empty()) {
        LOG_ERROR(ctx.fmtLoc(call->sourceNode) +
                  "sys.code_from: requires 1 argument (aiml source string)");
        ret_val = ctx.ir_gen->getInt32(0);
    } else {
        llvm::Type* const i8p = ctx.builder.getInt8Ty()->getPointerTo();
        llvm::Type* const i8  = ctx.builder.getInt8Ty();
        llvm::Value* const src = static_cast<llvm::Value*>(ctx.ir_gen->unwrap(visitExpression(call->args[0].get())));
        std::string startName;
        int8_t newCtxVal = 0;
        if (call->args.size() >= 2) {
            if (auto* const dict = dynamic_cast<DictLiteralExpr*>(call->args[1].get()); dict != nullptr) {
                auto itc = dict->entries.find("context");
                if (itc != dict->entries.end() && itc->second == "true") { newCtxVal = 1; }
                auto its = dict->entries.find("start");
                if (its != dict->entries.end()) { startName = its->second; }
            }
        }
        llvm::Value* startV = static_cast<llvm::Value*>(
            ctx.ir_gen->unwrap(ctx.ir_gen->createGlobalStringPtr(startName)));
        if (startV->getType() != i8p) { startV = ctx.builder.CreateBitCast(startV, i8p); }
        llvm::Function* const fn = ctx.getFunction("aiml_code_from_string", i8p, {i8p, i8p, i8});
        llvm::Value* const codePtr = ctx.builder.CreateCall(fn, {src, startV, ctx.builder.getInt8(newCtxVal)}, "code_from");
        ret_val = ctx.ir_gen->wrap(codePtr);
    }
    return ret_val;
}

// spec/58 §12.2: the export `exportName` of the group-interface value held by
// `giSym` — through the accessor `__gi_<export>` the lowered interface declares
// (§12.3).  The result is a ref<Iface> fat pointer: a borrow, never an owner.
IRValue* Compiler::emitGroupExport(Symbol* giSym, const std::string& gq, const std::string& exportName,
                                   CallExpr* site, std::string& ifaceTypeOut) {
    auto git = ctx.groupInterfaces.find(gq);
    if (git == ctx.groupInterfaces.end()) { return nullptr; }
    bool known = false;
    std::set<std::string> names;
    for (const auto& e : git->second.exports) { names.insert(e.first); if (e.first == exportName) { known = true; } }
    if (!known) {
        std::string list;
        for (const auto& n : names) { list += (list.empty() ? "" : ", ") + n; }
        LOG_ERROR((site != nullptr ? ctx.fmtLoc(site->sourceNode) : ctx.fmtLoc()) + "'" + exportName +
                  "' is not part of group interface '" + gq + "' (exports: " + list + ").");
        return nullptr;
    }
    ifaceTypeOut.clear();
    for (const auto& m : ctx.interfaces[gq].methods) {
        if (m.name == "__gi_" + exportName) { ifaceTypeOut = m.returnType; }
    }
    CallExpr acc("gi_group.__gi_" + exportName);
    if (site != nullptr) { acc.sourceNode = site->sourceNode; }
    return visitObjectMethodCall("gi_group", "__gi_" + exportName, giSym, &acc);
}


// spec/04_1 §3 + §7a: a written-out real constant is built in the type its context gives it.
// The literal visitor parses with std::stof because an untyped literal is f32 (spec/10); a later
// f32 -> f64 widening cannot recover the lost digits, so rebuild from the source text instead.
llvm::Constant* Compiler::floatLiteralIn(Expr* src, llvm::Type* dstTy) {
    if (src == nullptr || dstTy == nullptr || !dstTy->isFloatingPointTy()) { return nullptr; }
    auto* const lit = dynamic_cast<LiteralExpr*>(src);
    if (lit == nullptr) { return nullptr; }
    if (lit->type != "unknown" && lit->type != "f32" && lit->type != "f64") { return nullptr; }
    const std::string& sv = lit->value;
    const size_t at = (!sv.empty() && (sv[0] == '-' || sv[0] == '+')) ? 1 : 0;
    if (at >= sv.size()) { return nullptr; }
    // hex ("0x1E") is an integer literal even though it can carry an 'E'
    if (sv.size() > at + 2 && sv[at] == '0' && (sv[at + 1] == 'x' || sv[at + 1] == 'X')) { return nullptr; }
    // a real is written with a point or an exponent; anything else is an integer literal
    if (sv.find('.') == std::string::npos && sv.find('e') == std::string::npos &&
        sv.find('E') == std::string::npos) { return nullptr; }
    try {
        size_t used = 0;
        const float64_t d = std::stod(sv, &used);
        if (used != sv.size()) { return nullptr; }          // trailing junk: not a plain literal
        return llvm::ConstantFP::get(dstTy, d);         // rounds to dstTy's semantics
    } catch (...) { return nullptr; }
}

llvm::Value* Compiler::convertNumericArg(llvm::Value* v, llvm::Type* expected, Expr* src,
                                         const std::string& callee, size_t argNo) {
    if (v == nullptr || expected == nullptr) { return v; }
    llvm::Type* const actual = v->getType();
    if (actual == expected) { return v; }
    if (expected->isIntegerTy() && actual->isIntegerTy()) {
        const uint32_t want = expected->getIntegerBitWidth();
        const uint32_t have = actual->getIntegerBitWidth();
        if (want < have) { return ctx.builder.CreateTrunc(v, expected, "arg_trunc"); }
        // signed sources sign-extend (-1 stays -1); bool and unsigned sources zero-extend
        bool unsignedSrc = actual->isIntegerTy(1);
        if (!unsignedSrc && src != nullptr) {
            const std::string srcTy = declaredTypeOfExpr(src);
            unsignedSrc = srcTy == "u8" || srcTy == "u16" || srcTy == "u32" || srcTy == "bool";
        }
        return unsignedSrc ? ctx.builder.CreateZExt(v, expected, "arg_zext")
                           : ctx.builder.CreateSExt(v, expected, "arg_sext");
    }
    if (expected->isFloatingPointTy() && actual->isIntegerTy() && !actual->isIntegerTy(1)) {
        return ctx.builder.CreateSIToFP(v, expected, "arg_i2f");
    }
    if (expected->isFloatingPointTy() && actual->isFloatingPointTy()) {
        if (llvm::Constant* const c = floatLiteralIn(src, expected); c != nullptr) { return c; }   // spec/04_1 §7a
        return ctx.builder.CreateFPCast(v, expected, "arg_fpcast");
    }
    if (expected->isIntegerTy() && actual->isFloatingPointTy()) {
        LOG_ERROR((src != nullptr ? ctx.fmtLoc(src->sourceNode) : ctx.fmtLoc()) + "'" + callee + "': argument " +
                  std::to_string(argNo + 1) + " is a real number but the parameter is an integer — "
                  "write { cast: [value, i" + std::to_string(expected->getIntegerBitWidth()) +
                  "] } (no implicit float→integer, spec/13 §6)");
    }
    return v;
}

} // namespace AST
} // namespace AIML
