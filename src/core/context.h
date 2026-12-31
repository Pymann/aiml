#pragma once
#include <stdint.h>
#include "../sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "prefab_meta.h"
#include "clearance.h"
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Value.h>
#include <llvm/IR/GlobalVariable.h>
#include <map>
#include <string>
#include <cstdlib>   // std::getenv (modelRefcount env-read in ctor)
#include <memory>
#include <vector>
#include <cctype>
#include <functional>
#include <yaml-cpp/yaml.h>
#include "../../compiler.h" // For Symbol struct
#include <set>
#include "ir_generator.h"
#include "ownership_flow.h"   // spec/61 §4: OwnershipId / OwnershipPlan (LLVM-free)

namespace AIML {
    namespace AST {
        class Expr;
        class CallExpr;
        class GroupMethodsDecl;
        class ClassGroupDecl;
    }
}

    enum class AccessLevel : int32_t { Public, Private, Protected };
    
    struct Symbol {
        // --- Legacy LLVM pointers (being phased out) ---
        llvm::Value* alloca_inst = nullptr; // Address of the variable
        llvm::Type* type = nullptr;         // Type of the variable (ptr if alloca)
        llvm::Type* element_type = nullptr; // Type of the value stored (e.g. i32, Struct, or ptr)
        llvm::Type* key_type = nullptr;     // For maps
        llvm::Type* value_type = nullptr;   // For maps

        // --- New IR Abstraction pointers ---
        AIML::IRValue* ir_alloca_inst = nullptr;
        AIML::IRType* ir_type = nullptr;
        AIML::IRType* ir_element_type = nullptr;
        AIML::IRType* ir_key_type = nullptr;
        AIML::IRType* ir_value_type = nullptr;

        std::string typeName;     // Original AIML type string
        std::string className;    // Name of the class if this is an object or pointer to object
        bool is_const = false;
        bool is_volatile = false;
        bool is_global = false;   // True for module-level GlobalVariable (not a local alloca)
        std::string lifetime = "scope"; // spec/61 ownership: scope|persistent|consumed.
                                        // Metadata for the lifetime pass; drop emission is a later step.
        bool is_byref_arg = false; // True for list<T>/map<K:V> args passed by reference:
                                   // alloca holds a pointer-to-struct instead of the struct itself.
                                   // Method dispatch must dereference once before reaching the list/map.
        bool is_param = false;     // spec/61 §7.1: a function/method parameter — a BORROW by
                                   // default. Storing a ptr/ref param into a member/container is a
                                   // borrow-escape (warned; will become an error under Migration A).
        AIML::AST::OwnershipId ownershipId = AIML::AST::NoOwnership;  // spec/61 §4: ownership-plan slot id
        // spec/61 §6.3: a value-model local declared from a sharing VIEW (decl:[x,Model,{at:..}] /
        // {obj.field} / a container accessor) — its inline list/map heap ALIASES the container
        // element. Cheap for read-only use (no copy at decl), but if it ESCAPES by being returned it
        // must be deep-copied so the caller does not double-free the aliased buffer with the
        // container's own drop (9rooms load_entry_at / creature-cost helpers → drive_ai_combat).
        bool is_view_alias = false;
        // spec/61 §7: a value-model local that was copied from ANOTHER LOCAL
        // (`decl: [copy, Model, original]`).  The copy is member-wise: scalars are
        // independent, string/container fields are shared INCREF'd.  Without the incref
        // both share a buffer with rc=1, and the next member store of the copy frees
        // the ORIGINAL's string (found on the cache key in cosmos,
        // doc/spec/92 finding 5; probe tests/test_value_model_copy_share.aiml).  Separate
        // from is_view_alias, because that one additionally controls the escape behaviour (deep copy on
        // return/store) — a copy does not need that, it is already independent.
        bool is_copy_retain = false;
        llvm::AllocaInst* excRecordSlot = nullptr;
        bool paramOwnsRef = false;   // spec/61 §8: a value-model/shared param retained its own refs (moves like a local)   // catch var: its caught exception record slot (spec/61 §9.3)
        AccessLevel access = AccessLevel::Public; // Default for vars
    };

    class CompilerContext {
    public:
        using Evaluator = std::function<llvm::Value*(CompilerContext&, const YAML::Node&)>;
        using CompilerCallback = std::function<void(CompilerContext&, const YAML::Node&)>;

        struct Params {
             CompilerCallback compileCallback;
        } params;

        struct CompilerConfig {
            std::string entryPointName = "main";
            size_t stackSize = 1048576;
            size_t heapSize = 16777216;
            std::string target = "";
            std::string version = "1.0";
        };

        CompilerConfig config;

        // Compile Context State
        std::string currentClassName;

        struct FunctionInfo {
            llvm::Function* func = nullptr;
            std::vector<std::string> argNames;
            // spec/61 §6.2/§8 (memV3 borrow-check): declared parameter TYPE strings, parallel to
            // argNames — lets the caller-side borrow-check tell a by-value ptr<T> param (a MOVE)
            // from a ref<T> param (a borrow). Populated in visitFunction.
            std::vector<std::string> argTypeNames;
            // spec/61 §6.2/§10: the declared RETURN TYPE string (e.g. "ptr<Payload>", "i32"), so a
            // call site can tell a pointer-returning producer from a value one — used by the
            // value-list push check to reject `list<Model>.push({call:[fn]})` when fn returns ptr<T>.
            std::string returnTypeName;
            // spec/61 §3.1: per-parameter ownership qualifier, parallel to argNames.
            // "scope" (borrow, default) | "consumed" | "persistent". Read at the call site
            // to move a `consumed` argument out of the caller (drop the caller's ownership).
            std::vector<std::string> argLifetimes;
            AccessLevel access = AccessLevel::Public;
            // spec/65 F65-9: level/gateway of the function, taken over from FunctionDecl.
            // -1 = no annotation (NOT level 0, see F65-5/F65-22).
            int32_t clearance_level  = -1;
            int32_t clearance_grants = -1;
            uint64_t version = 1;             // Latest version (updated by visitTopLevel re-def)
            uint64_t compiled_version = 1;    // Version actually compiled into IR (set once in visitFunction)
            int32_t fptable_index = -1;           // Index in __aiml_fptable / fptable_current (-1 = not in table)
            std::string sourceYaml;           // YAML dump of the function AST node (for sys.bundle)
            std::set<std::string> referencedTypes; // User-defined types referenced in the body
            // spec/29_2 §16: user-defined functions that this body CALLS.
            // Without that a bundle was incomplete — the receiver reported
            // "Unknown function" after it was already on its way.
            std::set<std::string> referencedFuncs;
            // spec/62 §10.2: which built-in functions this body calls.
            // Needed for the purity check at bundling time (F62-102); the
            // location and a constant first argument are recorded too, because
            // F62-19/F62-20 distinguish exactly by those.
            struct BuiltinUse {
                std::string ns;
                std::string fn;
                std::string loc;
                std::string firstArgLiteral;
                bool        firstArgIsLiteral = false;
            };
            std::vector<BuiltinUse> referencedBuiltins;
            // spec/29_2 §22: which GLOBALS this body touches.  Without that a
            // bundle is incomplete as soon as a bundled function reads or writes a
            // global variable (measured: 'Undefined variable').
            std::set<std::string> referencedGlobals;
            bool deprecated = false;          // meta: [deprecated] → warn at each call site
            bool ownsReturn = false;          // spec/61 return-ownership: returns an owned heap box
        };

        struct StructMember {
            int32_t index;
            llvm::Type* type;
            std::string typeName;
            std::string alias;   // spec/15: externer Name, leer = Feldname
            AccessLevel access = AccessLevel::Public; // Default Public
            bool is_const = false;
            bool is_volatile = false;
            uint64_t version = 1; // Version of the field (u64)
            std::shared_ptr<AIML::AST::Expr> initValue;
            // classgroup sees-member: a wired COLLABORATOR pointer, not owned data.
            // Serialization skips it (spec/58 §9); also breaks the ser-schema
            // recursion of bidirectional sees cycles.
            bool is_collaborator = false;

            // AionDB secondary-index modifier (spec/45_db_indexed_fields.md).
            // Activated by 4th-position dict in model field: e.g.
            //   - [name, string, "", { db_indexed: true, unique: true }]
            // When set on a model used as Kv<string:Model>'s value type, the
            // compiler emits a sidecar Kv ("<main_name>__<field>") and hooks
            // set/delete to maintain it; auto-method findings_by_<field> /
            // finding_by_<field> resolves against the sidecar.
            bool db_indexed = false;
            std::string db_indexed_mode;   // "" | "lower"
            bool db_indexed_unique = false;
            bool db_indexed_skip_empty = false;
        };

        // Builtin method handler: receives base alloca (raw ptr), full CallExpr for
        // lazy arg evaluation, and an evaluator callback.
        using MethodHandler = std::function<AIML::IRValue*(
            CompilerContext& ctx,
            llvm::Value* baseAlloca,
            AIML::AST::CallExpr* call,
            std::function<AIML::IRValue*(AIML::AST::Expr*)> evalExpr)>;

        // Builtin namespace function handler: args are eagerly pre-evaluated.
        using FuncHandler = std::function<AIML::IRValue*(
            CompilerContext& ctx,
            const std::vector<AIML::IRValue*>& args)>;

        struct ClassInfo {
            llvm::StructType* type = nullptr;
            std::string name;
            uint64_t version = 1; // Version of the class (u64)
            std::map<std::string, StructMember> members;
            std::map<std::string, FunctionInfo> methods;

            // Inheritance and Composition
            std::string parentName;
            std::vector<std::string> interfaces;
            std::vector<std::string> usedModels;
            std::vector<std::string> objectFilesToLink;

            // Mangled names of compiled methods — used by dfsCollect to include
            // types that appear in method bodies (tracked via bundleTrackingTarget).
            std::vector<std::string> methodNames;

            bool isInterface = false;
            bool isModel = false;
            std::string primaryKey;   // empty = slot-index (i32); else field name + type determines eid type

            // Builtin dispatch (set for intrinsic types like buffer, process)
            bool isBuiltin = false;
            // When true the dispatch layer loads the handle ptr from the alloca before
            // invoking the MethodHandler (so handlers receive the ptr, not the alloca).
            // Existing builtins (socket, ws, process, buffer) load internally → false.
            // HTTP handles set this to true.
            bool preLoadBase = false;
            std::map<std::string, MethodHandler> builtinMethods;

            // Setter handler for property writes on builtin handle types
            // Signature: (ctx, base_i8ptr, new_value) -> void
            using SetterHandler = std::function<void(
                CompilerContext& ctx,
                llvm::Value* base,
                AIML::IRValue* newVal)>;
            std::map<std::string, SetterHandler> builtinSetters;

            // Source preservation (for sys.bundle)
            std::string sourceYaml;                // YAML dump of the class AST node
            std::set<std::string> referencedTypes; // User-defined types in members/methods

            // Hot-Reload: size info for calloc padding
            uint64_t compiled_version = 1; // Version actually compiled into IR (set once, never updated by re-def)
            int32_t packed_size = 0;   // Actual size of all declared fields (LLVM DataLayout)
            int32_t padded_size = 0;   // Next power-of-2 of packed_size (allocation size for calloc)

            // Mirror: sync/rpc annotations (from model: sync:[...] rpc:[...])
            std::vector<std::string> syncFields;
            std::vector<std::string> rpcMethods;

            // Heap serialization (spec 45): set during registerTypeDecl
            // when the struct has at least one heap field (string, list, map, buffer).
            // serNodesVar is the emitted @__aiml_sernodes_<Name> LLVM global.
            bool                  hasHeapFields  = false;
            llvm::GlobalVariable* serNodesVar    = nullptr;  // nullptr = not yet emitted
            int32_t               serNodesCount  = 0;
        };

        class Scope {
        public:
            std::map<std::string, Symbol> variables;
            Scope* parent = nullptr;
            Scope() = default;
            Scope(Scope* p) : parent(p) {}
        };

        struct Namespace {
            std::map<std::string, FunctionInfo> functions;
            std::map<std::string, ClassInfo> classes;
            std::map<std::string, std::map<std::string, int>> enums;
            std::map<std::string, Symbol> globals;
            // Builtin function dispatch (sys, io, time)
            std::map<std::string, FuncHandler> builtinFuncs;
            // Those of them that take no arguments: the handler never looks at any, so a
            // call with arguments must be refused at the call site (spec/23).
            std::set<std::string> noArgFuncs;
        };
        
    CompilerContext(llvm::LLVMContext& ctx, llvm::Module& mod, llvm::IRBuilder<>& b)
        : context(ctx), modulePtr(&mod), builder(b) {
        // AIML v2: read AIML_MODEL_REFCOUNT HERE, at construction, so `modelRefcount` is set
        // consistently in EVERY context from birth — including the header-only import sub-compilers
        // (which share/copy a context and register types BEFORE compile() runs its own env-read).
        // Otherwise a header-only pass with modelRefcount=false lays out a model's value-model
        // fields INLINE while the main compile (modelRefcount=true) emits incref/decref on them as
        // %M* pointers → an incref-on-struct IR verify failure / crash (the reaction/trigger cluster:
        // PendingReaction.sub). The later reads in compile()/registerTypes stay (idempotent).
        if (const char* const mr = std::getenv("AIML_MODEL_REFCOUNT"); mr != nullptr) {
            std::string s = mr;
            modelRefcount = !(s.empty() || s == "0" || s == "off" || s == "OFF" || s == "false" || s == "FALSE");
        }
        // spec/61 memory model (v3): gated by AIML_MEM_V3, read at construction (same reason as
        // modelRefcount above — every context, incl. header-only sub-compilers, must agree). Under
        // this gate the compiler emits the spec/61 target behavior incrementally (first: string
        // assignment = share/incref, §4). Default OFF → deployed/OFF path byte-identical.
        // spec/65 F65-22: read the clearance NOW, not only when an annotation
        // occurs — an invalid AIML_CLEARANCE must make a source WITHOUT `level:`
        // fail too, otherwise it silently falls back to trusted.
        (void)aiml::clearance::sessionClearance();
        if (const char* const mv = std::getenv("AIML_MEM_V3"); mv != nullptr) {
            std::string s = mv;
            memV3 = !(s.empty() || s == "0" || s == "off" || s == "OFF" || s == "false" || s == "FALSE");
        }
        // initialized lazily or explicitly later to avoid circular dependency here
        llvm::Type* const i32 = llvm::Type::getInt32Ty(context);
        llvm::Type* const p = llvm::PointerType::get(context, 0);
        llvm::StructType* jsTy = llvm::StructType::getTypeByName(context, "JsonStyle");
        if (jsTy == nullptr) { jsTy = llvm::StructType::create(context, {i32, p, p, i32, i32}, "JsonStyle"); }
        ClassInfo jsInfo;
        jsInfo.name = "JsonStyle";
        jsInfo.type = jsTy;
        jsInfo.isBuiltin = false;
        StructMember prettyMember; prettyMember.index = 0; prettyMember.type = i32; prettyMember.typeName = "i32";
        StructMember indentMember; indentMember.index = 1; indentMember.type = p; indentMember.typeName = "string";
        StructMember newlineMember; newlineMember.index = 2; newlineMember.type = p; newlineMember.typeName = "string";
        jsInfo.members["pretty"] = prettyMember;
        jsInfo.members["indent"] = indentMember;
        jsInfo.members["newline"] = newlineMember;
        StructMember bareMember; bareMember.index = 3; bareMember.type = i32; bareMember.typeName = "i32";
        jsInfo.members["bare"] = bareMember;   // spec/29 §5.2a: output without __type
        StructMember leanMember; leanMember.index = 4; leanMember.type = i32; leanMember.typeName = "i32";
        jsInfo.members["skip_empty"] = leanMember;   // spec/29 §5.2c: Leeres weglassen
        classes["JsonStyle"] = std::move(jsInfo);
        // spec/33_2 archive entries: registered here (like JsonStyle) so registerTypes builds their
        // release descriptor — a list<ptr<zip_entry>> frees each box and decrefs its name string.
        llvm::Type* const i64 = llvm::Type::getInt64Ty(context);
        auto entryInfo = [&](const char* nm, std::vector<llvm::Type*> fields,
                             std::vector<std::pair<const char*, const char*>> names) {
            llvm::StructType* st = llvm::StructType::getTypeByName(context, nm);
            if (st == nullptr) { st = llvm::StructType::create(context, fields, nm); }
            ClassInfo ci; ci.name = nm; ci.type = st; ci.isBuiltin = false;
            for (size_t k = 0; k < names.size(); ++k) {
                StructMember m; m.index = static_cast<int>(k); m.type = fields[k]; m.typeName = names[k].second;
                ci.members[names[k].first] = m;
            }
            classes[nm] = std::move(ci);
        };
        entryInfo("zip_entry", {p, i64, i64, i32, i32, i32, i32},
                  {{"name", "string"}, {"size", "i64"}, {"compressed_size", "i64"}, {"is_dir", "i32"},
                   {"crc32", "i32"}, {"method", "i32"}, {"_pad", "i32"}});
        entryInfo("tar_entry", {p, i64, i32, i32},
                  {{"name", "string"}, {"size", "i64"}, {"is_dir", "i32"}, {"mode", "i32"}});
    }

    // Original constructor was:
    // CompilerContext(llvm::LLVMContext& ctx, llvm::Module& mod, llvm::IRBuilder<>& b)
    //     : context(ctx), module(mod), builder(b) {}
    // The instruction implies a change to direct members and a default constructor.
    // However, to maintain functionality with the existing constructor, we'll add the new members.
    // If the intent was to replace the constructor, that would be a larger change.
    // For now, we'll assume the new members are added alongside the existing structure.

    llvm::LLVMContext& context;
    // spec/29_2 §15: a POINTER, not a reference — so that one context can serve
    // several modules one after another (load a library, then pipelines against it).
    // A reference could not be rebound; that was the reason why a
    // reusable context did not work until now.
    llvm::Module* modulePtr;
    llvm::Module& module() const { return *modulePtr; }

    /// spec/61 §5.7: the stride of ONE pointer-sized element slot — a
    /// string, a model handle, a `ptr<T>` box, a nested
    /// container.  8 on x86_64, **4 on wasm32**, and always from the TARGET
    /// DataLayout, never from the host's `sizeof(...)` (which is always 64-bit).
    ///
    /// ONE named size instead of a literal at every site: the
    /// literals `8` drifted apart and on 2026-10-15 cost the
    /// WASM client (list<string>.clear ran past the end with double the stride,
    /// Firefox: "index out of bounds").  Whoever writes a new site with
    /// pointer slots uses this function.
    int64_t ptrStride() const {
        return static_cast<int64_t>(module().getDataLayout().getPointerSize());
    }
    void setModule(llvm::Module& mod) { modulePtr = &mod; }
    llvm::IRBuilder<>& builder;
    std::unique_ptr<AIML::IRGenerator> ir_gen;

    // Helper: target's size_t-equivalent int type. i64 on x86_64, i32 on wasm32.
    // Use for libc-call args/returns (strlen, malloc, memcpy size, …) so the
    // call signature matches the target's libc.
    llvm::Type*  getSizeType()              { return builder.getIntNTy(module().getDataLayout().getPointerSizeInBits()); }
    llvm::Value* getSizeConst(uint64_t v)   { return llvm::ConstantInt::get(getSizeType(), v); }
    // Bring an integer to the target's size_t width: truncate if wider,
    // zero-extend if narrower.  Otherwise an i64 from the frontend does
    // not fit into a wasm32 `malloc(i32)`.
    llvm::Value* toSizeType(llvm::Value* v) {
        llvm::Type* const st = getSizeType();
        return v->getType() == st ? v : builder.CreateZExtOrTrunc(v, st, "as_size");
    }

    // spec/22 + spec/61 §9.3: the exception record is {object, free thunk, type tag}
    // — three pointers.  Size and field offsets come from the data layout, never
    // fixed 24/8/16: on wasm32 a pointer is 4 bytes, fixed offsets write
    // thunk and tag into nothing there.
    llvm::StructType* getExcRecordType() {
        llvm::PointerType* const p = llvm::PointerType::getUnqual(context);
        return llvm::StructType::get(context, {p, p, p});
    }
    uint64_t getExcRecordSize() {
        return module().getDataLayout().getTypeAllocSize(getExcRecordType());
    }
    // Field of the exception record: 0 = object, 1 = free thunk, 2 = type tag.
    llvm::Value* excRecordField(llvm::Value* rec, uint32_t idx, const char* name = "") {
        return builder.CreateStructGEP(getExcRecordType(), rec, idx, name);
    }

    // spec/22: `__cxa_throw` takes a std::type_info in position 2.  aiml selects the
    // handler itself (type tag in the record, catch-all clause), but the pointer must
    // not be null: Emscripten's JS `__cxa_throw` reads it immediately to build the message,
    // and with null it accessed outside memory ("memory access out of bounds").
    // Produces the same __class_type_info pair {vtable+2, type name} as clang.
    llvm::Constant* getExcTypeInfo(const std::string& className) {
        llvm::PointerType* const p = llvm::PointerType::getUnqual(context);
        const std::string mangled = std::to_string(className.size()) + className;
        const std::string tiName  = "_ZTI" + mangled;
        if (llvm::GlobalVariable* const hit = module().getNamedGlobal(tiName); hit != nullptr) { return hit; }

        llvm::Constant* const nameInit = llvm::ConstantDataArray::getString(context, mangled, true);
        auto* const nameGV = new llvm::GlobalVariable(module(), nameInit->getType(), true,
            llvm::GlobalValue::LinkOnceODRLinkage, nameInit, "_ZTS" + mangled);

        // The type_info pointer sits two slots after the start of the vtable (Itanium ABI).
        llvm::Constant* const vtable = llvm::cast<llvm::Constant>(
            module().getOrInsertGlobal("_ZTVN10__cxxabiv117__class_type_infoE", p));
        llvm::Constant* const vptr = llvm::ConstantExpr::getGetElementPtr(
            p, vtable, llvm::ConstantInt::get(getSizeType(), 2));

        llvm::StructType* const tiTy = llvm::StructType::get(context, {p, p});
        auto* const tiGV = new llvm::GlobalVariable(module(), tiTy, true,
            llvm::GlobalValue::LinkOnceODRLinkage,
            llvm::ConstantStruct::get(tiTy, {vptr, nameGV}), tiName);
        return tiGV;
    }

    // Helper: alloca in function entry block (prevents stack growth in loops)
    llvm::AllocaInst* createEntryAlloca(llvm::Type* ty, const std::string& name = "") {
        llvm::Function* fn = builder.GetInsertBlock()->getParent();
        llvm::BasicBlock& entry = fn->getEntryBlock();
        llvm::IRBuilder<> eb(&entry, entry.getFirstInsertionPt());
        return eb.CreateAlloca(ty, nullptr, name);
    }

    // Exception Handling State
    llvm::BasicBlock* catchBlock = nullptr;
    llvm::BasicBlock* currentExceptionBlock = nullptr;
    AIML::IRBlock* ir_exception_block = nullptr;

    // Helper: Get or declare __gxx_personality_v0
    llvm::FunctionCallee getPersonalityFunction() {
        llvm::FunctionType* const persType = llvm::FunctionType::get(
            llvm::Type::getInt32Ty(context), true // varargs (i32 (...))
        );
        return module().getOrInsertFunction("__gxx_personality_v0", persType);
    }

    // Symbol Table (Scope-aware in future)
    std::map<std::string, Symbol> symbol_table;

    // spec/61 lifetime: ordered per-scope cleanup list. One frame per block; a
    // deep-copied owned value-local (independent heap) registers a drop here at decl,
    // and visitBlockStmt emits aiml_ser_free_decoded for the frame (reverse order) at
    // normal block exit.  (A2: normal-exit only; return/break cleanup is a later step.)
    struct ScopeDrop {
        llvm::Value*          addr = nullptr;        // alloca of the owned value-local
        llvm::GlobalVariable* serNodes = nullptr;    // its class's @__aiml_sernodes global
        int32_t               serNodesCount = 0;
        int32_t                   kind = 0;              // 0 = model (aiml_ser_free_decoded),
                                                     // 1 = string (load char* → aiml_str_decref),
                                                     // 2 = list  (aiml_list_free(addr, elemKind, …)),
                                                     // 3 = map   (aiml_map_free(addr, keyKind, …)),
                                                     // 4 = owned new-box ptr<T> (load ptr →
                                                     //     aiml_ser_free_decoded(ptr) then free(ptr) shell),
                                                     // 5 = owned interface fat-pointer box (load {obj,vtable}
                                                     //     → call vtable's trailing __free_<Class> slot on obj)
        llvm::Type*           fatPtrType = nullptr;   // kind 5: AimlFatPtr_<Iface> struct type (GEP obj/vtable)
        int32_t                   ifaceMethodCount = 0;   // kind 5: interface method count = free-slot index
        int32_t                   elemKind = 0;          // kind 2: 0=scalar,1=string,2=model. kind 3: VALUE kind
        int64_t               elemSize = 0;          // kind 2 elemKind 2: elem stride. kind 3: VALUE stride
        int32_t                   keyKind = 0;           // kind 3: key kind (0 = scalar, 1 = string)
        int64_t               keyStride = 0;         // kind 3: key element stride
        AIML::AST::OwnershipId ownershipId = AIML::AST::NoOwnership;  // spec/61 §4: owning slot (mayDrop-gated)
        // spec/61 §7 managed string local (kind 1): the slot invariant is "null | one owned RC ref".
        // Its drop is null-safe (load; decref; store null) and a committed move nulls the slot rather
        // than erasing the drop, so Live|Moved control-flow merges free exactly once.
        bool                  managedStringSlot = false;
        // spec/61 §5 Option B (memV3): kind 2 where the slot holds a POINTER to a refcounted
        // list handle (not an inline struct) → drop = aiml_list_handle_release (decref; free
        // data+block at rc 0) after loading the pointer from the slot.
        bool                  isListHandle = false;
        bool                  paramRef = false;      // spec/61 §8: a parameter's own call reference (caller keeps its ref)
        bool                  ownedParamBox = false; // spec/61 §8: a ptr<T> parameter's box (moved in; freed unless moved on)
        std::string           debugName;             // AIML_TRACE_SYMBOL: source var name for lifetime tracing
        std::string           debugType;             // AIML_TRACE_SYMBOL: declared type name (list<>/map<>/model)
    };
    std::vector<std::vector<ScopeDrop>> cleanupStack;
    // spec/61 §9.3: exception unwind. kind 12 = caught exception record slot (end_catch + free
    // the object via the record's free thunk; elemKind 1 = rethrown → end_catch only).
    struct TryFrame { llvm::BasicBlock* dispatch; llvm::AllocaInst* excSlot; size_t frameBase; size_t tempFrameBase; };
    std::vector<TryFrame> tryStack;
    std::vector<std::set<llvm::Value*>> stmtDropSnapshot;   // drops bound before the current statement
    std::vector<const AIML::AST::Stmt*> stmtStack;
    std::map<std::string, llvm::BasicBlock*> unwindPadCache;
    std::map<llvm::Value*, std::string> traceDeclarationSites; // diagnostic-only source locations


    // spec/61 §3.1 (consumed parameters): visitFunction stages a `consumed` handle
    // parameter's callee-drop here, and the NEXT visitBlockStmt (the function body) drains
    // these into its own cleanup frame — so an un-consumed consumed-param is freed at
    // function-body exit (the linear-obligation safety net) unless a push/return/store
    // consumes it first (consumeLocalDrop removes it, exactly like a scope local).
    std::vector<ScopeDrop> pendingParamDrops;

    // spec/61 §4: the current function's ownership plan (borrowed, set by visitFunction via an
    // RAII guard). When present, visitBlockStmt gates each registered scope-drop through
    // mayDrop() — a drop fires only for a provably-owned, un-rebound slot. nullptr (e.g. module
    // init outside a function) → the pre-plan behaviour (emit as registered).
    const AIML::AST::OwnershipPlan* ownershipPlan = nullptr;

    // spec/61 render-temporaries: owned heap-string TEMPORARIES (interpolation results)
    // created while compiling a statement.  One frame per statement (visitStatement).  A
    // temp consumed by decl-init / push / set / return is removed (moved); the remainder
    // (e.g. borrowed call args like set_text, which copy synchronously) is decref'd at
    // statement end.  This reclaims the unnamed `"${…}"` temporaries that drive the
    // client render-`populate` leak, which decl-local drops cannot reach.
    std::vector<std::vector<llvm::Value*>> stmtTempStack;
    // Runtime ownership of statement temporaries. Slots are reset on EVERY execution,
    // including loop conditions; pads only load slots, never branch-local SSA values.
    struct StatementTemp {
        llvm::Value* value;
        llvm::Type* storedType;
        ScopeDrop drop;
    };
    struct StatementTempFrame {
        llvm::Function* function = nullptr;
        std::vector<llvm::Instruction*> resetPoints;
        std::vector<StatementTemp> temps;
    };
    std::vector<StatementTempFrame> statementTemps;


    // spec/61: master switch for automatic drop/decref EMISSION.  OFF by default —
    // the model/string scope-drops + render-temp decrefs are correct on the aiml test
    // suite but regressed 9rooms_v2 (login/deckset KV paths not covered by the suite).
    // Registration/consume logic stays active (harmless when nothing is emitted); flip
    // this ON only after server-connected 9rooms e2e validation.  See spec/61 §8.
    // 2026-09-10: DEFAULT OFF again — with the drops ON the 9rooms suite double-frees on real
    // aliasing (shallow container/model member-stores from borrows) in ~20% of tests, and the
    // Increment-C deep-copy changes aliasing semantics (logic regressions).  Compiler::compile()
    // sets this from AIML_LIFETIME_DROPS (unset ⇒ OFF; =1 ⇒ ON; the mem-sanitizer harness sets
    // =1).  Re-enable by default only once the FULL 9rooms suite passes with it on.
    bool lifetimeDropsEnabled = false;
    // AIML v2 reference-semantics for heap-field models (doc/aiml_v2_memory_model.md +
    // aiml_v2_impl_plan.md). When ON, a model with heap fields is a refcounted heap object
    // (aiml_model_alloc/incref/decref); locals/fields/elements hold %M*. DEFAULT OFF (env
    // AIML_MODEL_REFCOUNT) — the v1 inline-value-model path — until the phased representation
    // change (P1–P6) lands and the full 9rooms suite is green with it. INERT until then.
    bool modelRefcount = false;
    // spec/61 memory model (v3): the compiler's DEFAULT memory model (Entscheidung 2026-09-20/21 —
    // v1/OFF and v2 are no longer maintained). When ON, the compiler emits the spec/61 target
    // behavior. Opt OUT for A/B comparison with AIML_MEM_V3=0 (parsed in the ctor). See
    // spec/61_memory_management.
    bool memV3 = true;

    // spec/73: code obfuscation, copied from the compiler options at ctx setup.
    // obfuscateLevel 0 = off (default), 1 = data, 2 = + opaque branches on marked
    // functions.  density 1/2/3 = low/medium/high.  seed drives the per-site
    // randomness (0 = pick a fixed default).  A function opts in with
    // `decorator: [obfuscate]` and out with `decorator: [no_obfuscate]` (spec/55).
    int32_t      obfuscateLevel   = 0;
    uint64_t obfuscateSeed    = 0;
    int32_t      obfuscateDensity = 2;

    // spec/04_1 §3 + §7a: the type a written-out real literal is BUILT in, set by the context
    // that is about to consume it (an f64 decl, return, parameter or store).  nullptr = no
    // context, and an untyped real literal is f32 (spec/10).  Without this an f64 initialiser
    // like `{ "/": [1.0, 3.0] }` was computed in f32 and only the result widened, so every
    // digit past the 8th was lost before the f64 ever saw it.
    llvm::Type* floatLitTy = nullptr;

    // spec/43_0 §7.1: the real width the surrounding context wants for a CALL's result.  Unlike
    // floatLitTy this is NOT cleared when descending into a call, because the scalar math
    // functions are overloaded on it: `decl: [v, f64, { call: [math.exp, 1.0] }]` must compute in
    // f64.  (floatLitTy is cleared there on purpose, so a literal ARGUMENT keeps its f32 default
    // and no builtin suddenly receives a double where it declared a float.)
    llvm::Type* floatResultTy = nullptr;
    // Set while a chained builtin call (`req.params.get(k)`, `url.get_param.get(k)`) evaluates
    // its field accessor: the chain operates on the parser's AimlHttpMap directly, so the
    // memV3 managed-handle conversion of that field is skipped (see builtin_registry http getters).
    bool httpMapRawView = false;
    // spec/61 §10 owning-cycle lint: run once per compile (set by the first visitFunction).
    bool ownCycleLintDone = false;
    // spec/61 §5.1 (memV3): stable runtime TYPE-IDs for recursive types referenced by an
    // AIML_TD_PTR_REF node — assigned on demand while building descriptors; each is registered
    // (id → descriptor) in the __aiml_init prologue so the clone/free walkers can recurse.
    std::map<std::string, int32_t> modelTypeIds;
    int32_t nextModelTypeId = 0;
    int32_t getModelTypeId(const std::string& name) {
        auto it = modelTypeIds.find(name);
        if (it != modelTypeIds.end()) { return it->second; }
        const int32_t id = nextModelTypeId++;
        modelTypeIds[name] = id;
        return id;
    }
    std::map<std::string, FunctionInfo> functions;
    // spec/61 return-ownership: ORIGINAL (un-mangled) short names of functions/methods
    // declared `owns_return: true`. Captured at parse-order (before method-name mangling)
    // so a call site's dotted `functionName` (e.g. `<.cards.get_base`) can be matched by its
    // trailing identifier — mirrors the `.get_copy` suffix precedent in the ownership analyzer.
    std::set<std::string> ownsReturnFns;
    // spec/61: a producer short name → the set of declared RETURN TYPES of producers with that name.
    // A short name alone is ambiguous — a container builtin `.get` collides with user producer `get`
    // methods (e.g. deck/lobby/match service `get` → *Resp), which wrongly classified a borrowed
    // `decl [hnd, ptr<RpcHandler>, {call: handlers.get}]` as an owned interface box → double-free of
    // the registered handler on every dispatch. freshOwned/visitDeclStmt therefore require the
    // producer's return type to match the decl's owned type, not just the name.
    std::map<std::string, std::set<std::string>> ownsReturnFnTypes;
    // spec/61: does a producer named `shortName` return a value whose type matches an owned local of
    // declared type `declType`? Guards the return-ownership classification against short-name
    // collisions (container `.get`/`.at` builtins vs user producer methods).
    // spec/61 §3: ref<list|map|buffer> is not a valid type — a container is already a shared handle.
    static bool isRefContainerType(const std::string& t) {
        return t.rfind("ref<list<", 0) == 0 || t.rfind("ref<map<", 0) == 0
            || t == "ref<buffer>" || t.rfind("ref<buffer<", 0) == 0 || t.rfind("ref<cascade<", 0) == 0;
    }
    std::string refContainerError(const std::string& what, const std::string& t) const {
        return what + " has type '" + t + "' — ref<" + t.substr(4, t.size() - 5) + "> is not a valid type:"
            " a container is already a shared handle, use '" + t.substr(4, t.size() - 5) + "' (spec/61 §3)";
    }
    // spec/02 + spec/13 §4: `any` is never a container element type (no release class, spec/61 §2.1).
    // Returns the offending container name ("" = ok).
    static std::string anyElementContainer(const std::string& t) {
        static const char* kContainers[] = {"list", "map", "buffer", "chan", "array", "dyn_array", "iterator", "cascade"};
        std::vector<std::string> open;
        for (size_t i = 0; i < t.size(); ++i) {
            const char c = t[i];
            if (c == '<') {
                size_t b = i;
                while (b > 0 && (aiml::ascii_isalnum(static_cast<unsigned char>(t[b - 1])) != 0 || t[b - 1] == '_')) { --b; }
                open.push_back(t.substr(b, i - b));
            } else if (c == '>') {
                if (!open.empty()) { open.pop_back(); }
            } else if (!open.empty() && t.compare(i, 3, "any") == 0
                       && (i == 0 || !(aiml::ascii_isalnum(static_cast<unsigned char>(t[i - 1])) != 0 || t[i - 1] == '_'))
                       && (i + 3 >= t.size() || !(aiml::ascii_isalnum(static_cast<unsigned char>(t[i + 3])) != 0 || t[i + 3] == '_'))) {
                for (const char* k : kContainers) { if (open.back() == k) { return open.back(); } }
            } else {
                // No other case.
            }
        }
        return "";
    }
    std::string anyElementError(const std::string& what, const std::string& t) const {
        return what + " has type '" + t + "' — 'any' is not allowed as a container element type"
            " (spec/02, spec/13 §4). For heterogeneous elements declare an `- interface:` (spec/19 §2) that"
            " the element classes implement and use list<ptr<MyIface>>, or a common base model (list<ptr<Base>>)";
    }
    bool ownsReturnMatches(const std::string& shortName, const std::string& declType) const {
        if (ownsReturnFns.count(shortName) == 0) { return false; }
        auto it = ownsReturnFnTypes.find(shortName);
        if (it == ownsReturnFnTypes.end()) { return false; }
        return it->second.count(declType) > 0;
    }
    // spec/61 §3.2 Part 2: the subset of ownsReturnFns whose return TYPE is `string`. A producer
    // string result used as a TRANSIENT sub-expression (not bound to a local) must be decref'd at
    // statement end — registered as an owned stmt-temp at the call site (aiml_str_decref). Gated on
    // string specifically because that temp mechanism is string-only (a list/model producer temp
    // would be wrongly decref'd). Matched by the call's trailing identifier, like ownsReturnFns.
    std::set<std::string> stringProducerFns;
    std::map<std::string, ClassInfo> classes; // Class Registry
    std::map<std::string, std::map<std::string, int>> enums; // Enum Registry
    std::map<std::string, std::map<int, std::string>> enumLabels; // enum name → id → display label
    std::map<std::string, std::string> enumSources;          // enum name → YAML source (for sys.bundle)
    // spec/29_2 §22: source text of every top-level `decl`, so that sys.bundle can send
    // along a global variable that is used.  Without that a bundle is
    // incomplete as soon as a bundled function touches a global
    // (measured: "Undefined variable (set target)").
    std::map<std::string, std::string> globalSources;        // global var → YAML source

    /// Unused-enumerator analysis (spec/49): every enum member declared in THIS
    /// module (qualified enum name → set of member names), the members actually
    /// referenced as `Enum.Member`, and each enum's declaration source location.
    /// Merged up the AIMLCompiler sub-compiler hierarchy (allEnumDeclMembers /
    /// allEnumUsedMembers) exactly like prefabDecls/prefabUses, so the top-level
    /// build warns on declared-but-never-referenced members.  Keyed identically
    /// to `enums` (qualified name) so decl and use sets line up.
    std::map<std::string, std::set<std::string>> enumDeclMembers;
    std::map<std::string, std::set<std::string>> enumUsedMembers;
    std::map<std::string, std::string>            enumDeclLoc;   // enum name → "file:line: "
    std::map<std::string, std::string> interfaceSources;     // interface name → YAML source (for sys.bundle)

    // Cascade Registry — a cascade is an algebraic sum type: it has multiple
    // named nodes; each node carries a distinct bytecode id and a payload
    // (list of typed fields).  Serializes as `list<i32>` = [id, f0, f1, ...]
    // with nested cascade-typed fields expanding recursively.
    struct CascadeFieldInfo {
        std::string name;         // auto-generated at parse-time if compact form
        std::string typeName;     // resolved lazily (may reference forward-decl'd type)
        std::string defaultValue; // literal or empty
    };
    struct CascadeNodeInfo {
        std::string name;
        int32_t         id = -1;
        std::string label;
        std::vector<CascadeFieldInfo> fields;
    };
    struct CascadeInfo {
        std::string name;
        std::string opcode;   // optional enum typing element 0 (node id); "" = none
        std::vector<CascadeNodeInfo> nodes;
        // Convenience lookups derived at registration time:
        std::map<int, size_t>         byId;    // id → index into `nodes`
        std::map<std::string, size_t> byName;  // node-name → index
    };
    std::map<std::string, CascadeInfo> cascades;     // Cascade Registry
    std::map<std::string, std::string> cascadeSources; // cascade name → YAML source

    // Union registry (spec/78).  A tagged sum type: a closed set of member types
    // with a numeric discriminator enum (`type_enum`).  All dispatch is numeric
    // (F78-3): byType maps each member type name → its type_enum integer value,
    // resolved once at registration from the enum.  No string compare of types
    // anywhere downstream — this table is the only type-name → number mapping.
    struct UnionInfo {
        std::string name;                            // qualified union name ("Shape")
        std::string typeEnum;                        // qualified discriminator enum ("ShapeKind")
        std::vector<std::string> types;              // member type names, declaration order
        std::map<std::string, int> byType;           // member type → its type_enum value (F78-3)
        std::string sourceYaml;                      // for sys.bundle (spec/29 §3.3)
    };
    std::map<std::string, UnionInfo> unions;         // Union Registry
    std::map<std::string, std::string> unionSources; // union name → YAML source

    // spec/78 §4/§8 (Slice 2): a visitor class `class{renders: <Union>, rules: [{on: V, def}]}`
    // that dispatches over a union.  handlerByType maps each member type → the emitted handler
    // function name (`<Visitor>__<Variant>`); returnType is the common handler return type (the
    // value of a 2b `{dispatch:[Visitor, u]}`).  carrier/carrierType name the 2c carrier-threaded
    // form (carrier empty ⇒ 2b free dispatch).  Dispatch is a numeric tag switch (F78-3).
    struct UnionVisitorInfo {
        std::string name;                            // visitor class name
        std::string unionName;                       // the union it renders (qualified)
        std::map<std::string, std::string> handlerByType;   // member type → handler fn name
        std::string returnType;                      // common handler return type ("" / void = none)
        std::string carrierType;                     // 2c: carrier type (empty ⇒ 2b free form)
    };
    std::map<std::string, UnionVisitorInfo> unionVisitors;   // visitor class name → info

    // spec/78 F78-6a (1a): the active union-narrowing guards.  While compiling the then-branch of
    // `if { call: [x.is, T] }` (x a union), (x, T) is pushed here; a `{cast: [x, T]}` is a static
    // error unless the matching pair is present.  A local, flow-insensitive, sound rule.
    std::vector<std::pair<std::string, std::string>> unionNarrowings;

    // spec/78: is `typeName` a registered union? (numeric, name-keyed lookup).
    bool isUnionType(const std::string& typeName) const {
        return unions.count(typeName) != 0 || unions.count(qualify(typeName)) != 0;
    }
    // spec/78: the UnionInfo for a (possibly unqualified) union name, or nullptr.
    const UnionInfo* unionInfoFor(const std::string& typeName) const {
        auto it = unions.find(typeName);
        if (it == unions.end()) { it = unions.find(qualify(typeName)); }
        return it == unions.end() ? nullptr : &it->second;
    }
    // spec/78: the heap box every union value points at — { i32 tag, i8* payload }.
    // A single module-global named struct shared by construction, access and drop,
    // so all sites agree on the layout without a per-union type.
    llvm::StructType* getUnionBoxType() {
        llvm::StructType* t = llvm::StructType::getTypeByName(context, "AimlUnionBox");
        if (t == nullptr) {
            t = llvm::StructType::create(
                context,
                { llvm::Type::getInt32Ty(context), llvm::PointerType::get(context, 0) },
                "AimlUnionBox");
        }
        return t;
    }

    // Function-cascade method pool (spec/57).  M1a: pool declaration + wiring.
    struct CascadeClassInfo {
        std::string name;
        std::string boundName;   // the cascade or enum it renders
        bool        bindsEnum = false;  // false = cascade, true = enum
        std::string carrier;     // entry carrier type
        std::string taker;       // exit carrier type
        std::vector<std::string> members;  // rule-holding class names
    };
    std::map<std::string, CascadeClassInfo> cascadeClasses;   // CascadeClass Registry

    /// ClassGroup Registry (spec/58) — synthesized container-class names.  On
    /// {new: <container>}, visitNewExpr calls the synthesized `<container>___ctor`
    /// to allocate every instance and back-patch the sees pointers.
    std::set<std::string> classGroupContainers;
    // spec/58 §11: every classgroup declaration seen, by name — populated per-unit in
    // registerTypeDecl for LOCAL and IMPORTED units alike, so a `subgroups:` target defined in
    // another file can be resolved cross-unit.  Points at AST kept alive by the import machinery.
    std::map<std::string, AIML::AST::ClassGroupDecl*> classGroupDecls;

    /// External `groupmethods:` blocks (spec/58 §1.1/§11) collected during type
    /// registration, awaiting merge into their target classgroup.  Cross-file:
    /// the block and its target group may live in different units, so the methods
    /// are recorded here (raw ptrs into an AST kept alive by `astKeepAlive`) and
    /// folded in by mergeGroupMethods once the target group is in scope.  Entries
    /// are removed as they are consumed.
    std::vector<AIML::AST::GroupMethodsDecl*> pendingGroupMethods;
    /// Keeps imported sub-file ASTs alive for the whole compilation so the raw
    /// pointers in `pendingGroupMethods` (and their FunctionDecls) stay valid.
    /// `shared_ptr<void>` with a typed deleter avoids needing the AST types
    /// complete in this header.
    std::vector<std::shared_ptr<void>> astKeepAlive;

    /// Prefab Registry — maps every `- prefab:` name declared locally or in a
    /// (transitively) imported module to the set of its declared child names.
    /// Populated during registerTypes so that checkPrefabUsage can statically
    /// verify engine.instantiate("<Name>") (Tier 1) and child-addressing method
    /// calls like inst.set_text("<child>", …) (Tier 2).  A prefab with no
    /// children still gets an (empty) entry, so `.count(name)` answers the
    /// Tier-1 "is this a known prefab?" question.  See spec/44_8_prefab_static.md.
    std::map<std::string, std::set<std::string>> prefabDecls;
    // ── Tier 4, input reachability (spec/44_8) ──────────────────────────
    // The check runs as a WHOLE-PROGRAM pass like Tier 3: a prefab
    // is declared in one file and often operated in another, so
    // a per-module check would be a false positive.  Hence a registry
    // that is merged upwards across the sub-compilers like prefabDecls.
    std::map<std::string, aiml::prefab::Meta> prefabMeta;
    // Name -> instance methods that are called somewhere on one of its instances
    // (not only child methods): set_input_transparent is the escape hatch
    // of F44_8-1, the read methods decide F44_8-5 and F44_8-6.
    std::map<std::string, std::set<std::string>> prefabInstMethods;
    // Name -> a child name was NOT passed as a literal.  Then the
    // read analysis is incomplete (Tier 2 limit) and F44_8-6 stays silent.
    std::set<std::string> prefabDynamicChild;
    // Name -> child names whose visibility is set at RUNTIME
    // (set_child_visible).  Stacked alternatives are built this way in real code,
    // not with `visible: false` -- without this escape hatch
    // F44_8-4 reports every stack (measured on 9rooms: AckDot, LoginScene,
    // CardEditorScene, 22 false alarms in total).
    std::map<std::string, std::set<std::string>> prefabVisibleManaged;

    // Name -> finished location prefix of the declaration ("file:line:column: ").
    // The dead-prefab warning only arises in the whole-program pass, where the
    // AST node is long gone -- without this marker it names at best
    // the file (spec/49 F49-100).
    std::map<std::string, std::string> prefabDeclLoc;

    /// Prefab names instantiated (via engine.instantiate("<literal>")) anywhere
    /// in THIS module's bodies.  Collected by checkPrefabUsage; merged up the
    /// sub-compiler hierarchy (AIMLCompiler::allPrefabUses) so the top-level
    /// build can warn on declared-but-never-instantiated prefabs (Tier 3
    /// dead-prefab).  See spec/44_8_prefab_static.md.
    std::set<std::string> prefabUses;

    /// spec/66 §5.6 — services declared in THIS module (name -> decl location) and
    /// the ones something in this module uses (endpoint body, `__describe`, facade
    /// instance).  Merged up the sub-compiler hierarchy exactly like the prefab
    /// sets, so the top-level build can refuse a service nothing touches.
    std::map<std::string, std::string> serviceDecls;
    std::set<std::string> serviceUses;
    /// Is a body generated by the service synthesis running right now?  A call from
    /// within it does not count as a use — otherwise the generated dispatch keeps
    /// its own service alive and §5.6 never finds anything.
    bool inServiceSynthFn = false;

    /// Prefab-report mode (`--prefab-report`): when set, checkPrefabUsage also
    /// emits tab-separated fact records into `prefabReportLines` (declarations,
    /// engine.instantiate sites, spawn/payload_spawn wiring, child accesses).
    /// These are merged up the sub-compiler chain and printed once at the top
    /// level instead of producing a binary.  See spec/44_8_prefab_static.md.
    bool reportPrefabs = false;
    std::vector<std::string> prefabReportLines;

    /// Alias — named alias for a primitive type carrying widget metadata.
    /// Used by cascade payloads for role names (VALUE, COUNT, SIDES, ...) that
    /// map to i32 but rendere as constrained numeric inputs.
    struct AliasInfo {
        std::string name;
        std::string typeName;      // underlying type
        std::string label;
        std::string minValue;
        std::string maxValue;
        std::string defaultValue;
    };
    std::map<std::string, AliasInfo> aliases;

    // Interface Registry — name → ordered method signatures.  Used for:
    //   1. resolving ptr<Interface> as a fat-pointer type (obj_ptr + vtbl_ptr)
    //   2. vtable slot lookup at method-call sites
    //   3. vtable generation for classes that implement interfaces
    struct InterfaceMethod {
        std::string name;
        std::string returnType;
        std::vector<std::pair<std::string, std::string>> args; // [argName, argType]
        std::vector<std::string> argLifetimes;                 // spec/61 §3.1, parallel to args
    };
    struct InterfaceInfo {
        std::string name;
        std::vector<InterfaceMethod> methods;        // ordered, slot = index
        llvm::StructType* fatPtrType = nullptr;      // {i8* obj, i8* vtbl}, cached
    };
    std::map<std::string, InterfaceInfo> interfaces;
    // spec/58 §12 group interfaces: qualified name → the namespace it was declared
    // in + its [instance, interface] exports as written (duplicates kept, GI-3).
    struct GroupInterfaceInfo {
        std::string ns;
        std::vector<std::pair<std::string, std::string>> exports;
    };
    std::map<std::string, GroupInterfaceInfo> groupInterfaces;

    // Namespace & Import State
    std::string currentNamespace;
    std::map<std::string, Namespace> namespaces;
    Scope* currentScope = nullptr;
    Namespace* currentNs = nullptr;
    
    std::set<std::string> loadedFiles; // Full paths to loaded files
    std::vector<std::string> objectFilesToLink;
    std::string compilerPath; // Path to the aiml executable
    std::function<void(const std::string&)> resolveImportCallback;
    
    bool jitMode = false;
    bool headerOnlyMode = false;
    bool libraryMode = false;  // skip __aiml_init/fptable/schemas for import-only objects
    bool inTopLevelInit = false;  // true while emitting __aiml_init body (top-level stmts)

    // Lib init function names from imported files — called at start of __aiml_init
    std::vector<std::string> libInitFuncNames;
    // Set by library-mode compile — the init function name for this module
    std::string libInitFuncName;

    // Source location tracking for log.* calls (Spec 46)
    std::string currentSourceFile;   // Relative path of file being compiled
    std::string currentFunctionName; // Name of the function/method currently being compiled
    int32_t         currentLine = -1;    // 1-based line of the statement being compiled (-1 = unknown)
    int32_t         currentColumn = -1;  // 1-based column of that statement (spec/49 F49-100; -1 = unknown)
    // Decorator list of the function currently being compiled (spec/55).
    // Set at visitFunction entry, restored at exit.  Empty vector = plain fn.
    std::vector<std::string> currentFunctionDecorators;
    // Per-def `static_off: [...]` opt-outs of the function currently being compiled — for
    // codegen-time diagnostics (e.g. "fresh_string_return"). Set at visitFunction entry, restored
    // at exit. (The parser-pass static checks read FunctionDecl::staticOff directly.)
    std::vector<std::string> currentFunctionStaticOff;
    // Return type name of the current function (e.g. "string", "i32") — the
    // return-wrap logic needs it to know whether e.g. `vocab` applies.
    std::string              currentFunctionReturnType;
    // spec/61 §3.2: true iff the current function's return is `lifetime: producer`
    // (ownsReturn) — the caller ADOPTS the returned value (no incref). visitRetStmt
    // needs this to safely deep-free an owned value-model local whose string field is
    // being returned (§6.2 T1): the incref+owner-drop only balances when the caller adopts.
    bool                     currentFunctionOwnsReturn = false;
    // spec/61 §5.4: set by visitExprStmt when the statement's DIRECT expression is a `list.pop` whose
    // result is discarded → the pop handler releases the drained element (aiml_list_pop_free) instead
    // of leaking it. Consumed (cleared) by the pop handler; only a top-level discarded pop sets it.
    bool                     popResultDiscarded = false;
    // spec/71 §1.3: `{ at: [vals, i] }` on a value list<M> where a ref<M>/ptr<M> is wanted (a return,
    // a set target) yields the element ADDRESS — what the retired `vals.get(i)` handed out.  Set by
    // the consumer right before it evaluates the at-expression; visitAtExpr consumes it.
    bool                     atAddressWanted = false;

    // Returns an AIML-source location prefix for diagnostic messages.
    // Format: "file:line: " or "file (in func): " or "file: " or "".
    // Prepend to LOG_ERROR messages; C++ file:line is appended by the macro.
    std::string fmtLoc() const {
        if (currentSourceFile.empty()) { return ""; }
        std::string loc = currentSourceFile;
        if (currentLine > 0) {
            loc += ":" + std::to_string(currentLine);
            // spec/49 F49-100: include the column when the current statement carried
            // one, so no-argument fmtLoc() findings name file:line:col, not file:line.
            if (currentColumn > 0) { loc += ":" + std::to_string(currentColumn); }
        } else if (!currentFunctionName.empty()) {
            loc += " (in " + currentFunctionName + ")";
        } else {
            // No other case.
        }
        return loc + ": ";
    }

    std::string fmtLoc(const YAML::Node& node) const {
        if (currentSourceFile.empty()) { return ""; }
        std::string loc = currentSourceFile;
        if (node.IsDefined()) {
            const int32_t ln = node.Mark().line;
            if (ln >= 0) {
                /* file:line:col — the column was already available in Mark() and was
                 * never printed, so a tool could only map a finding to the
                 * line, not to the token (cosmos spec/98 F98-9). */
                loc += ":" + std::to_string(ln + 1);
                const int32_t cl = node.Mark().column;
                if (cl >= 0) { loc += ":" + std::to_string(cl + 1); }
                return loc + ": ";
            }
        }
        // Fall back to currentLine from visitStatement — include the column too
        // (spec/49 F49-100), so a diagnostic on a node without a YAML Mark still
        // names file:line:col instead of file:line.
        if (currentLine > 0) {
            loc += ":" + std::to_string(currentLine);
            if (currentColumn > 0) { loc += ":" + std::to_string(currentColumn); }
            return loc + ": ";
        }
        if (!currentFunctionName.empty()) {
            loc += " (in " + currentFunctionName + ")";
        }
        return loc + ": ";
    }

    // Same, with an explicit fallback line for AST nodes whose `sourceNode` was
    // never filled in.  A `- call:` statement carries its line only in
    // `sourceLine` (statement_builder), so fmtLoc(node) alone fell back to
    // `currentLine` — which, in an AST pass that runs after parsing, points at
    // the END of the file.  A diagnostic that names the wrong line costs exactly
    // the time it was meant to save (measured 2026-10-15 on the prefab child check:
    // location line 29, reported line 120 = last line).
    std::string fmtLoc(const YAML::Node& node, int32_t fallbackLine) const {
        return fmtLoc(node, fallbackLine, -1);
    }

    // With column: since spec/49 F49-100 a statement carries its position as
    // sourceLine AND sourceColumn (set where capturedLine is set).  Without
    // the column fallback every check that runs over an AST node without a
    // YAML mark reported column 0 -- that was the "column is partial" item.
    std::string fmtLoc(const YAML::Node& node, int32_t fallbackLine,
                       int32_t fallbackColumn) const {
        if (node.IsDefined() && node.Mark().line >= 0) { return fmtLoc(node); }
        if (!currentSourceFile.empty() && fallbackLine > 0) {
            std::string loc = currentSourceFile + ":" + std::to_string(fallbackLine);
            if (fallbackColumn > 0) { loc += ":" + std::to_string(fallbackColumn); }
            return loc + ": ";
        }
        return fmtLoc(node);
    }

    // Lint: identifiers (variable/arg/field/function/class/interface names) must
    // be at least 3 characters.  Catches loop-counter style like `k`/`i`/`n` and
    // forces names that read at the call-site without context.  Returns true
    // when the name is valid; emits LOG_ERROR and returns false otherwise.
    // `kind` describes the role for the diagnostic (e.g. "variable", "argument").
    bool validateIdentifier(const std::string& name, const std::string& kind,
                            const YAML::Node& srcNode,
                            int32_t fallbackLine = -1, int32_t fallbackColumn = -1) const {
        if (name.size() >= 3) { return true; }
        // Empty names indicate a parser bug, reported elsewhere — don't double-log.
        if (name.empty()) { return true; }
        LOG_ERROR(fmtLoc(srcNode, fallbackLine, fallbackColumn) + kind + " name '" + name +
                  "' is shorter than 3 characters — pick a descriptive name (spec/49 §23)");
        return false;
    }

    // Prefab names and prefab child names must be at least 5 characters.  A
    // prefab and its children are addressed BY NAME across files (engine.
    // instantiate, spawn:, set_text/set_texture/child_clicked), so a terse name
    // like `bg` / `btn` reads as noise at every call-site and collides easily.
    // Stricter than validateIdentifier's 3-char floor because these names form
    // the UI's cross-file wiring vocabulary.  See spec/44_8_prefab_static.md.
    bool validatePrefabName(const std::string& name, const std::string& kind,
                            const YAML::Node& srcNode) const {
        if (name.size() >= 5) { return true; }
        if (name.empty()) { return true; }   // parser bug, reported elsewhere
        LOG_ERROR(fmtLoc(srcNode) + kind + " name '" + name +
                  "' is shorter than 5 characters — prefab and child names are "
                  "referenced by name across files; pick a descriptive name "
                  "(>=5 chars) (spec/44_8)");
        return false;
    }

    // Hot-Reload: next free fptable slot index (incremented in visitFunction)
    int32_t fptable_next_index = 0;

    // When non-empty, name of the function/class currently being compiled.
    // getLLVMType uses this to record transitive type dependencies for sys.bundle.
    std::string bundleTrackingTarget;

    // Type names that could not be resolved.  resolveType reports the
    // error and falls back to i32, so that compilation continues —
    // otherwise there would only be the first error per file.  The price is a
    // CASCADE: every method on such a variable reports again.  Whoever registers
    // here allows the follow-up messages to stay silent (spec/49).
    std::set<std::string> unknownTypeNames;
    // Variables whose type could not be resolved.
    std::set<std::string> unknownTypedVars;

    // When non-empty, the type name of the current set-statement target variable.
    // Used by sys.deserialize to infer the type without an explicit second argument.
    std::string deserializeTargetType;
    // spec/10: expected type of a list literal as a call argument (`list<T>`).  Without it
    // `[]` would not be typeable; for non-empty literals it serves as a cross-check.
    std::string listLiteralArgType;

    // Set by visitCall before dispatching db namespace functions when a
    // DictLiteralExpr option bag is present (e.g. {persist: true}, {layout: "column"}).
    bool        dbOpenPersist      = false;
    bool        dbOpenIndexDump    = false;   // spec/31 §6.2.1: {index_dump: true}
    bool        dbOpenColumnLayout = false;
    llvm::Value* dbOpenBasePathVal = nullptr;  // null = default "./aiondb/"

    // spec/23 §5.1: sys.exe option bag, set by visitCall before the sys.exe builtin runs.
    struct ExeOptions {
        llvm::Value* cwd = nullptr;
        llvm::Value* env = nullptr;
        llvm::Value* timeout = nullptr;
        llvm::Value* stdinPath = nullptr;
        llvm::Value* stdoutPath = nullptr;
        llvm::Value* stderrPath = nullptr;
        llvm::Value* statusFile = nullptr;
        bool shell = false;
        bool capture = false;
        bool detach = false;
        bool shellSet = false;
        bool captureSet = false;
        bool detachSet = false;   // a literal said so
        // spec/62 F62-27: an ExeOptions value — the call's own, or the step's
        // exec_defaults (F62-61).  A pointer to the model; literal options override it.
        llvm::Value* model = nullptr;
    } exeOpts;
    const void* exeOptsModelArg = nullptr;   // the argument exeOpts.model came from

    // Tracking for Kv.get / Kv.get_copy dispatch so visitDeclStmt can enforce
    // the correct decl-type ↔ method pairing:
    //   decl: [p, T,      kv.get_copy(k)]  → deep-copy at decl site
    //   decl: [p, ptr<T>, kv.get(k)]       → zero-copy view
    //   decl: [p, T,      kv.get(k)]       → ERROR (shallow memcpy with heap-shared pointers)
    //   decl: [p, ptr<T>, kv.get_copy(k)]  → ERROR (deep-copy wasted on a view)
    // See doc/issue/kv_get_mutate_set_same_key_crash.md.
    bool        kvGetCopy           = false;   // last dispatched Kv method was get_copy
    bool        kvGetCalled         = false;   // last dispatched Kv method was get or get_copy
    std::string kvGetValueType;                // V from Kv<K:V> for diagnostic messages

    // Transient: the CallExpr currently being dispatched.  Set by visitCall
    // before invoking a builtinFunc lambda so the lambda can inspect literal
    // args (e.g. asset registry compile-time validation of gl.tex("stem")).
    // Reset after dispatch — do not hold across nested calls.
    AIML::AST::CallExpr* currentCall = nullptr;

    // Set by visitCall for db.query option bags:
    // {where: fn_name}, {order_by: "field"}, {dir: "asc"/"desc"}, {limit: N}, {offset: N}
    std::string dbQueryStoreType;   // type of the first arg (e.g. "Store<Score>") for order_by field lookup
    std::string dbQueryWhere;       // predicate function name (empty = no filter)
    std::string dbQueryOrderBy;     // field name (empty = no sort)
    int32_t     dbQueryOrderDir = 0; // 0 = asc, 1 = desc
    int32_t     dbQueryLimit    = -1; // -1 = no limit
    int32_t     dbQueryOffset   = 0;

    // Recursively collects all user-defined type names from a type expression.
    // Handles list<T>, map<K,V> (and nesting thereof).  Only names found in
    // classes (non-builtin), enumSources, or interfaceSources are emitted.
    void collectUserTypes(const std::string& typeName, std::set<std::string>& out) const {
        if (typeName.empty()) { return; }
        // list<T>
        if (typeName.size() > 5 && typeName.rfind("list<", 0) == 0 && typeName.back() == '>') {
            collectUserTypes(typeName.substr(5, typeName.size() - 6), out);
            return;
        }
        // cascade<X>  — the inner name is a top-level cascade decl
        if (typeName.size() > 8 && typeName.rfind("cascade<", 0) == 0 && typeName.back() == '>') {
            std::string inner = typeName.substr(8, typeName.size() - 9);
            if (cascades.count(inner) != 0U) { out.insert(inner); }
            return;
        }
        // map<K:V>  (AIML uses colon as separator)
        if (typeName.size() > 4 && typeName.rfind("map<", 0) == 0 && typeName.back() == '>') {
            std::string inner = typeName.substr(4, typeName.size() - 5);
            const size_t sep = inner.find(':');
            if (sep != std::string::npos) {
                collectUserTypes(inner.substr(0, sep), out);
                collectUserTypes(inner.substr(sep + 1), out);
            }
            return;
        }
        // Direct type — emit only if user-defined
        if (classes.count(typeName) != 0U && !classes.at(typeName).isBuiltin) {
            out.insert(typeName);
        }
        else if (enumSources.count(typeName) != 0U) {
            out.insert(typeName);
        }
        else if (interfaceSources.count(typeName) != 0U) {
            out.insert(typeName);
        } else {
            // no other case
        }
    }

    // Helper: Qualify name with current namespace
    std::string qualify(const std::string& name) const {
        if (currentNamespace.empty()) { return name; }
        return currentNamespace + "." + name;
    }

    // Builtins whose buffer<u8> result is a NEW buffer (never one of their arguments): as a
    // call argument it is a temporary to release, as a `return` value it cannot alias a local.
    static bool isFreshBufferBuiltin(const std::string& fn) {
        static const std::set<std::string> fresh = {
            "bytes.slice", "bytes.concat", "bytes.from_be32", "bytes.from_u8", "bytes.from_hex",
            "bytes.from_string", "bytes.read_file", "bytes.zlib", "bytes.zlib_at",
            "bytes.delta_apply", "bytes.file_slice", "fsmeta.xattr_get", "base64.decode", "base64.url_decode" };
        return fresh.count(fn) > 0;
    }

    // The `classes` key of the class whose methods are being compiled.  The class
    // walk sets currentClassName to the declared (short) name, but a class under
    // `- namespace:` is registered as ctx.qualify(name) — every lookup of the
    // enclosing class (signatures, member types) goes through this.
    std::string currentClassKey() {
        if (currentClassName.empty() || classes.count(currentClassName) != 0U) { return currentClassName; }
        std::string q = qualify(currentClassName);
        return classes.count(q) != 0U ? q : currentClassName;
    }

    // AIML v2 (doc/aiml_v2_impl_plan.md): is `typeName` a model that uses reference semantics —
    // i.e. a refcounted heap object (aiml_model_alloc, %M* everywhere)? True only when the
    // AIML_MODEL_REFCOUNT flag is ON and the type is a user MODEL with heap fields. A scalar-only
    // model, a class, an interface, or the flag being OFF all return false → the v1 inline-value
    // path is used unchanged. This is THE single gate for every v2 model-representation branch, so
    // that OFF stays byte-for-byte the v1 compiler. `bare` strips a leading ptr<>/ref<> wrapper.
    bool isRefcountModel(const std::string& typeName) const {
        std::string bare = typeName;
        if ((bare.rfind("ptr<", 0) == 0 || bare.rfind("ref<", 0) == 0) && !bare.empty() && bare.back() == '>') {
            bare = bare.substr(4, bare.size() - 5);
        }
        // spec/61 §6.2: `shared<T>` is an opt-in refcounted co-owned handle. Under AIML_MEM_V3 it
        // reuses the (well-tested) v2 refcounted-object machinery — %M* alloc/incref/decref,
        // member auto-deref, list<%M*> elements — WITHOUT the global modelRefcount flag: only the
        // `shared<>`-wrapped type is a refcount model, the bare `T` stays a value model.
        const bool sharedWrap = (bare.rfind("shared<", 0) == 0 && bare.back() == '>');
        if (sharedWrap) { bare = bare.substr(7, bare.size() - 8); }
        // Gate: the global v2 flag OR a memV3 shared<> wrapper enables refcount semantics.
        if (!modelRefcount && !(memV3 && sharedWrap)) { return false; }
        auto it = classes.find(bare);
        if (it == classes.end() || !it->second.isModel || it->second.isBuiltin) { return false; }
        // An explicit `shared<T>` opts into heap co-ownership regardless of whether T has
        // heap fields — the user asked for a refcounted %M* handle. The global modelRefcount
        // path keeps the v2 optimization (heap-field-less value models need no refcount).
        if (memV3 && sharedWrap) { return true; }
        return it->second.hasHeapFields;
    }

    // spec/61 §8: a by-value return of a value model/class with heap fields hands the caller an
    // owning value (the callee moves a local or deep-copies a borrowed/aliased source).
    // spec/61 §8: a plain ptr<T> return (user class / interface box) hands the caller ownership.
    bool isOwnedBoxReturn(const std::string& t) const {
        if (!(t.size() > 5 && t.rfind("ptr<", 0) == 0 && t.back() == '>')) { return false; }
        std::string b = t.substr(4, t.size() - 5);
        if (interfaces.count(b) != 0U) { return true; }
        if (isUnionType(b)) { return true; }   // spec/78: ptr<Union> return owns its box
        auto it = classes.find(b);
        return it != classes.end() && !it->second.isBuiltin && it->second.type != nullptr
            && classGroupContainers.count(b) == 0U && cascadeClasses.count(b) == 0U;
    }
    bool isOwningReturnType(const std::string& t) const { return t == "string" || isOwnedValueReturn(t) || isOwnedBoxReturn(t); }
    bool isOwnedValueReturn(const std::string& t) const {
        auto it = classes.find(t);
        return it != classes.end() && it->second.hasHeapFields && !it->second.isBuiltin
            && !isRefcountModel(t) && classGroupContainers.count(t) == 0U && interfaces.count(t) == 0U
            && cascadeClasses.count(t) == 0U;
    }

    // spec/61 §5 Option B (memV3): true iff `typeName` is a container that is represented as a
    // refcounted HANDLE (an 8-byte pointer) under memV3 — list<T>/map<K:V>/cascade<X>/buffer.
    // Used wherever a container crosses a value boundary as a POINTER (function return type, and
    // — see §5 — model fields / by-ref params already handle this). OFF → always false.
    // spec/61 §8: container parameters pass the handle (list/map/buffer/cascade).
    static bool isByrefParamType(const std::string& t) {
        return t.rfind("list<", 0) == 0 || t.rfind("map<", 0) == 0 || t == "buffer" || t.rfind("buffer<", 0) == 0
            || t.rfind("cascade<", 0) == 0;
    }
    bool isMemV3ContainerHandle(const std::string& typeName) const {
        if (!memV3) { return false; }
        return (typeName.rfind("list<", 0) == 0 && typeName.back() == '>')
            || (typeName.rfind("map<", 0) == 0 && typeName.back() == '>')
            || (typeName.rfind("cascade<", 0) == 0 && typeName.back() == '>')
            || typeName == "buffer"
            || (typeName.rfind("buffer<", 0) == 0 && typeName.back() == '>');
    }

    // Helper: Get LLVM Type from string
    // spec/44_5 rpc_event — the ONE LLVM layout, mirrors AimlRpcEvent (mirror_runtime.cpp, static_asserts
    // there): { i8* method, i32 net_id, i32 arg, i32 arg_kind, i8* arg_blob, i32 arg_blob_len,
    //           i32 peer_id, i32 kind, i64 request_id }.  Natural alignment on both 64-bit and wasm32.
// spec/44_5 §7.1: per class, its rpc methods after synthesis (method, args model, receive thunk).
    struct RpcMethodEntry { std::string method; std::string argsModel; std::string thunk; std::vector<std::pair<std::string, std::string>> params; };
    std::map<std::string, std::vector<RpcMethodEntry>> rpcMethodsByClass;
        llvm::StructType* rpcEventType() {
        if (auto* const t = llvm::StructType::getTypeByName(context, "rpc_event"); t != nullptr) { return t; }
        auto* const i8p = llvm::Type::getInt8Ty(context)->getPointerTo();
        auto* const i32 = llvm::Type::getInt32Ty(context);
        auto* const i64 = llvm::Type::getInt64Ty(context);
        return llvm::StructType::create(context, {i8p, i32, i32, i32, i8p, i32, i32, i32, i64}, "rpc_event");
    }
    llvm::Type* getLLVMType(const std::string& typeName) {
        if (typeName == "" || typeName == "<.balance" || typeName == "${ { +: [a, b] } }") {
             LOG_ERROR(fmtLoc() + "CRITICAL ERROR: getLLVMType called with invalid typeName: '" + typeName + "'");
             throw std::runtime_error("INVALID TYPE NAME FOUND: " + typeName);
        }
        LOG_DEBUG("getLLVMType: '" + typeName + "'");

        // Check for Enums (Trace back to i32)
        if (enums.count(typeName) != 0U) {
             return llvm::Type::getInt32Ty(context);
        }

        // Aliases: resolve to the underlying type.  The widget metadata
        // (label/min/max/default) is only consulted at UI-render time.
        if (aliases.count(typeName) != 0U) {
             return getLLVMType(aliases.at(typeName).typeName);
        }

        // cascade<X>: the wire format (and initial in-memory representation)
        // matches the bytecode signature `[node_id, field0, field1, ...]`
        // recursively.  So cascade<X> re-uses the list<i32> LLVM layout.
        // Higher-level operations (typed field access, widget binding,
        // serialize helpers) go through the cascade name looked up in
        // `cascades[typeName-innerX]` at the call site.
        if (typeName.rfind("cascade<", 0) == 0 && typeName.back() == '>') {
            return getLLVMType("list<i32>");
        }

        // Check for List type: "list<T>"
        if (typeName.rfind("list<", 0) == 0 && typeName.back() == '>') {
            std::string innerType = typeName.substr(5, typeName.length() - 6);
            // Note: the list struct layout is always { i32, i32, i8* } regardless of T.
            // The inner type is resolved lazily at element access time.  Do NOT call
            // getLLVMType(innerType) here — it would spuriously error on forward-declared
            // types during Phase-A sibling type registration.
            std::string structName = "list_" + innerType;
            llvm::StructType* listType = llvm::StructType::getTypeByName(context, structName);

            if (listType == nullptr) {
                // Define struct { i32 size, i32 capacity, T* data }
                std::vector<llvm::Type*> members;
                members.push_back(llvm::Type::getInt32Ty(context)); // size
                members.push_back(llvm::Type::getInt32Ty(context)); // capacity
                members.push_back(llvm::PointerType::get(context, 0)); // Opaque pointer to data array

                listType = llvm::StructType::create(context, members, structName);
            }
            return listType;
        }

        // Check for User-Defined Classes (skip builtins — they have their own
        // type definition further below, even if type != nullptr for GEP purposes)
        if (classes.count(typeName) != 0U && classes[typeName].type != nullptr && !classes[typeName].isBuiltin) {
            if (!bundleTrackingTarget.empty() && functions.count(bundleTrackingTarget) != 0U) {
                functions[bundleTrackingTarget].referencedTypes.insert(typeName);
            }
            return classes[typeName].type;
        }
        // Try resolving with current namespace (e.g. "Point" -> "my.lib.Point")
        // Skip builtins here too — they have explicit type definitions below.
        std::string qualified = qualify(typeName);
        if (classes.count(qualified) != 0U && classes[qualified].type != nullptr && !classes[qualified].isBuiltin) {
            if (!bundleTrackingTarget.empty() && functions.count(bundleTrackingTarget) != 0U) {
                functions[bundleTrackingTarget].referencedTypes.insert(qualified);
            }
            return classes[qualified].type;
        }

        // Check for Pointer type: "ptr<T>" or "ref<T>"
        if ((typeName.rfind("ptr<", 0) == 0 || typeName.rfind("ref<", 0) == 0) && typeName.back() == '>') {
            std::string innerType;
            if (typeName.rfind("ptr<", 0) == 0) { innerType = typeName.substr(4, typeName.length() - 5); }
            else { innerType = typeName.substr(4, typeName.length() - 5); } // ref< is also 4 chars

            // ptr<Interface> = fat pointer { i8* obj, i8* vtbl }.  Resolved via
            // ctx.interfaces — the interface must be registered.  spec/61 §5.4:
            // ref<Interface> is a BORROW of the same fat pointer (same representation,
            // only ownership differs) — resolve it to the SAME AimlFatPtr_<Iface> so a
            // borrowed interface (e.g. a `list<ptr<Iface>>`/store `.get` result bound to
            // ref<Iface>) has one uniform {obj,vtable} layout for dispatch.
            auto ifaceIt = interfaces.find(innerType);
            if (ifaceIt != interfaces.end()) {
                if (ifaceIt->second.fatPtrType == nullptr) {
                    auto* const i8p = llvm::PointerType::get(context, 0);
                    ifaceIt->second.fatPtrType = llvm::StructType::create(
                        context, {i8p, i8p}, "AimlFatPtr_" + innerType);
                }
                return ifaceIt->second.fatPtrType;
            }

            // Opaque pointer: the LLVM layout is independent of the pointee, so
            // resolve the inner type LAZILY (at deref / member-access), NEVER here.
            // Eagerly resolving it would (a) spuriously fail/mis-default a forward-
            // declared or cyclic class type to i32 (crashing a later member call),
            // exactly the reason list<T> above skips inner resolution — and this is
            // what lets a classgroup sees-member be typed as a sibling's not-yet-
            // synthesized subclass (spec/58, bidirectional sees cycles).
            return llvm::PointerType::get(context, 0); // Opaque pointer
        }

        // spec/61 §6.2: shared<T> is an 8-byte opaque handle to a refcounted %M* block (reuses
        // the v2 model-refcount runtime). Inner type resolved lazily at member access, like ptr<>.
        if (typeName.rfind("shared<", 0) == 0 && typeName.back() == '>') {
            return llvm::PointerType::get(context, 0);
        }

        // Check for Map type: "map<K:V>"
        if (typeName.rfind("map<", 0) == 0 && typeName.back() == '>') {
             LOG_DEBUG("Parsing Map Type: '" + typeName + "'");
             // Split K and V
             std::string content = typeName.substr(4, typeName.length() - 5);
             const size_t sepPos = content.find(':');
             
             if (sepPos != std::string::npos) {
                 std::string keyTypeStr = content.substr(0, sepPos);
                 std::string valTypeStr = content.substr(sepPos + 1);

                 // Trim spaces
                 keyTypeStr.erase(0, keyTypeStr.find_first_not_of(' '));
                 keyTypeStr.erase(keyTypeStr.find_last_not_of(' ') + 1);
                 valTypeStr.erase(0, valTypeStr.find_first_not_of(' '));
                 valTypeStr.erase(valTypeStr.find_last_not_of(' ') + 1);
                 
                 LOG_DEBUG("KeyType: '" + keyTypeStr + "', ValType: '" + valTypeStr + "'");
                 
                 // Trim spaces? Assuming no spaces for now or strict parsing
                 llvm::Type* const keyType = getLLVMType(keyTypeStr);
                 llvm::Type* valType = nullptr;
                 if (valTypeStr == "any") {
                      valType = llvm::Type::getInt8Ty(context)->getPointerTo();
                 } else {
                      valType = getLLVMType(valTypeStr);
                 }
                 
                 if (keyType == nullptr || valType == nullptr) {
                     LOG_ERROR(fmtLoc() + "Failed to resolve key/val types for map");
                     return nullptr; 
                 }
                 
                  std::string structName = "map_" + keyTypeStr + "_" + valTypeStr;
                  llvm::StructType* mapType = llvm::StructType::getTypeByName(context, structName);
                  
                  if (mapType == nullptr) {
                      // Struct: { i32 size, i32 capacity, i32* occupied, K* keys, V* values }
                      std::vector<llvm::Type*> members;
                      members.push_back(llvm::Type::getInt32Ty(context)); // size
                      members.push_back(llvm::Type::getInt32Ty(context)); // capacity
                      members.push_back(llvm::PointerType::get(context, 0)); // occupied (i32*)
                      members.push_back(llvm::PointerType::get(context, 0)); // keys (K*)
                      members.push_back(llvm::PointerType::get(context, 0)); // values (V*)
                      
                      mapType = llvm::StructType::create(context, members, structName);
                  }
                  return mapType;
             } else {
                 LOG_ERROR(fmtLoc() + "Separator ':' not found in map type content: " + content);
             }
        }

        // Check for dyn_array<T> — heap-allocated, runtime-sized → stored as i8*
        if (typeName.rfind("dyn_array<", 0) == 0 && typeName.back() == '>') {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }

        // Check for fixed-size array type: "array<T:N>" or "array<T:N:M>" etc.
        if (typeName.rfind("array<", 0) == 0 && typeName.back() == '>') {
            std::string inner = typeName.substr(6, typeName.size() - 7); // strip "array<" and ">"
            // Split on ':'  →  e.g. "f32:64" or "f32:4:4" or "i32:3:4:5"
            std::vector<std::string> parts;
            size_t pos = 0;
            while (pos < inner.size()) {
                const size_t sep = inner.find(':', pos);
                if (sep == std::string::npos) { parts.push_back(inner.substr(pos)); break; }
                parts.push_back(inner.substr(pos, sep - pos));
                pos = sep + 1;
            }
            if (parts.size() >= 2) {
                llvm::Type* const elemType = getLLVMType(parts[0]);
                uint64_t totalCount = 1;
                for (size_t i = 1; i < parts.size(); ++i) {
                    totalCount *= std::stoull(parts[i]);
                }
                return llvm::ArrayType::get(elemType, totalCount);
            }
        }

        // Check for array type: "type-size"
        const size_t hyphenPos = typeName.rfind('-');
        
        if (hyphenPos != std::string::npos) {
            std::string baseTypeStr = typeName.substr(0, hyphenPos);
            std::string sizeStr = typeName.substr(hyphenPos + 1);
            
            // Check if sizeStr is numeric
            if (!sizeStr.empty() && std::all_of(sizeStr.begin(), sizeStr.end(), &aiml::ascii_isdigit)) {
                llvm::Type* const baseType = getLLVMType(baseTypeStr);
                const uint64_t size = std::stoull(sizeStr);
                
                return llvm::ArrayType::get(baseType, size);
            }
        }

        if (typeName.rfind("ptr<", 0) == 0 && typeName.back() == '>') {
            return getLLVMType(typeName.substr(4, typeName.length() - 5))->getPointerTo();
        }
        if (typeName.rfind("ref<", 0) == 0 && typeName.back() == '>') {
            return getLLVMType(typeName.substr(4, typeName.length() - 5))->getPointerTo();
        }
        if (typeName == "ptr") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        
        if (typeName == "any") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }

        // ── Math value types ──────────────────────────────────────────────
        // These are real structs on the stack (not i8* pointers).
        // The LLVM StructType is created once and cached by name.
        {
            auto makeMathF4 = [&](const char* nm) -> llvm::Type* {
                llvm::StructType* t = llvm::StructType::getTypeByName(context, nm);
                if (t == nullptr) { t = llvm::StructType::create(context,
                    {llvm::Type::getFloatTy(context), llvm::Type::getFloatTy(context),
                     llvm::Type::getFloatTy(context), llvm::Type::getFloatTy(context)}, nm); }
                return t;
            };
            if (typeName == "vec2") {
                llvm::StructType* t = llvm::StructType::getTypeByName(context, "vec2");
                if (t == nullptr) { t = llvm::StructType::create(context,
                    {llvm::Type::getFloatTy(context), llvm::Type::getFloatTy(context)}, "vec2"); }
                return t;
            }
            if (typeName == "vec3") { return makeMathF4("vec3"); }
            if (typeName == "vec4") { return makeMathF4("vec4"); }
            if (typeName == "quat") { return makeMathF4("quat"); }
            if (typeName == "mat4") {
                llvm::StructType* t = llvm::StructType::getTypeByName(context, "mat4");
                if (t == nullptr) { t = llvm::StructType::create(context,
                    {llvm::ArrayType::get(llvm::Type::getFloatTy(context), 16)}, "mat4"); }
                return t;
            }
            if (typeName == "ivec2") {
                llvm::StructType* t = llvm::StructType::getTypeByName(context, "ivec2");
                if (t == nullptr) { t = llvm::StructType::create(context,
                    {llvm::Type::getInt32Ty(context), llvm::Type::getInt32Ty(context)}, "ivec2"); }
                return t;
            }
            if (typeName == "ivec3") {
                llvm::StructType* t = llvm::StructType::getTypeByName(context, "ivec3");
                if (t == nullptr) { t = llvm::StructType::create(context,
                    {llvm::Type::getInt32Ty(context), llvm::Type::getInt32Ty(context),
                     llvm::Type::getInt32Ty(context), llvm::Type::getInt32Ty(context)}, "ivec3"); }
                return t;
            }
        }

        if (typeName == "i8" || typeName == "i8_least" || typeName == "i8_fast") { return llvm::Type::getInt8Ty(context); }
        if (typeName == "i16") { return llvm::Type::getInt16Ty(context); }
        if (typeName == "i32") { return llvm::Type::getInt32Ty(context); }
        if (typeName == "i64") { return llvm::Type::getInt64Ty(context); }
        if (typeName == "f32") { return llvm::Type::getFloatTy(context); }
        if (typeName == "f64") { return llvm::Type::getDoubleTy(context); }
        if (typeName == "bool") { return llvm::Type::getInt8Ty(context); }
        if (typeName == "void") { return llvm::Type::getVoidTy(context); }
        if (typeName == "string") { return llvm::Type::getInt8Ty(context)->getPointerTo(); } // char*
        if (typeName == "path")   { return llvm::Type::getInt8Ty(context)->getPointerTo(); } // interned char*

        // HTTP handle types — all opaque i8* pointers to heap-allocated C structs
        // (struct type for GEP is stored in ClassInfo.type, retrieved via ctx.classes)
        if (typeName == "url")                  { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "url_credential")       { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "http_server_handle")   { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "http_route_handle")    { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "http_request_handle")  { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "http_response_handle") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "http_client_handle")   { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "http_session_handle")  { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "fs_options")           { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "Globber")              { return llvm::Type::getInt8Ty(context)->getPointerTo(); }   // spec/42_1
        
        // Unsigned aliases (LLVM types are sign-agnostic)
        if (typeName == "u8") { return llvm::Type::getInt8Ty(context); }
        if (typeName == "u16") { return llvm::Type::getInt16Ty(context); }
        if (typeName == "u32") { return llvm::Type::getInt32Ty(context); }
        if (typeName == "u64") { return llvm::Type::getInt64Ty(context); }
        
        // fn<params:ret> — function pointer stored as opaque i8*
        if (typeName.rfind("fn<", 0) == 0 && typeName.back() == '>') {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }

        // iterator<T> — opaque heap pointer to AimlIterator
        if (typeName.rfind("iterator<", 0) == 0 && typeName.back() == '>') {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }

        // buffer<T> — template param is ignored, all buffers share the same struct layout
        if (typeName.rfind("buffer<", 0) == 0 && typeName.back() == '>') {
            return getLLVMType("buffer");
        }
        if (typeName == "buffer") {
            llvm::StructType* bufferType = llvm::StructType::getTypeByName(context, "buffer");
            if (bufferType == nullptr) {
                 // Struct: { i32 size, i32 capacity, i32 readIndex, i32 writeIndex, i8* data }
                 std::vector<llvm::Type*> members;
                 members.push_back(llvm::Type::getInt32Ty(context)); // size (used bytes)
                 members.push_back(llvm::Type::getInt32Ty(context)); // capacity (alloc bytes)
                 members.push_back(llvm::Type::getInt32Ty(context)); // readIndex
                 members.push_back(llvm::Type::getInt32Ty(context)); // writeIndex
                 members.push_back(llvm::Type::getInt8Ty(context)->getPointerTo()); // data
                 
                 bufferType = llvm::StructType::create(context, members, "buffer");
            }
            return bufferType;
        }

        if (typeName == "file_handle") { return llvm::Type::getInt8Ty(context)->getPointerTo(); } // FILE*
        if (typeName == "process") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }     // ProcessHandle*
        // spec/33_2 §6.1: an open ZIM archive, released by zim.close or at scope end
        if (typeName == "zim_handle") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }  // ZimHandle*
        if (typeName == "socket_handle") { return llvm::Type::getInt8Ty(context)->getPointerTo(); } // AimlSocket*
        if (typeName == "tls_socket_handle") { return llvm::Type::getInt8Ty(context)->getPointerTo(); } // AimlTlsSocket*
        if (typeName == "ws_handle") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }          // AimlWs*
        // spec/29_2 §14a: the context as a value — a handle on a live
        // compiler instance (AIMLCompiler*), opaque like ssh_session.
        if (typeName == "ctx_handle")  { return llvm::Type::getInt8Ty(context)->getPointerTo(); }     // AIMLCompiler*
        if (typeName == "ssh_session") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }     // AimlSshSession* (spec/32_6)
        if (typeName == "ssh_channel") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }     // AimlSshChannel*
        if (typeName == "ssh_test_server") { return llvm::Type::getInt8Ty(context)->getPointerTo(); } // AimlSshTestServer* (Testbereich)
        if (typeName == "ldap_handle") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }     // AimlLdap* (spec/67)
        if (typeName == "audio_handle") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }       // V1 sentinel (asset registry)
        if (typeName == "prefab_instance") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }  // AimlPrefabInstance*
        if (typeName == "connector") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }      // AimlConnector*
        if (typeName == "tensor") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }       // AimlTensor*
        if (typeName == "any") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }         // void*

        // gltf handle types — all opaque i8* pointers
        if (typeName == "gltf_scene")     { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gltf_node")      { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gltf_mesh")      { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gltf_primitive") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gltf_material")  { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gltf_animation") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gltf_skin")      { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gltf_texture")   { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gltf_image")     { return llvm::Type::getInt8Ty(context)->getPointerTo(); }

        // gl handle types — all opaque i8* pointers
        if (typeName == "gl_buffer")       { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gl_vao")          { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gl_shader")       { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gl_texture")      { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gl_cubemap")      { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gl_timer_query")  { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gl_framebuffer")  { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gl_renderbuffer") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "gl_mesh")         { return llvm::Type::getInt8Ty(context)->getPointerTo(); }

        // engine / input handle types
        if (typeName == "window_handle")   { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "input_event")     { return llvm::Type::getInt8Ty(context)->getPointerTo(); }

        // audio handle types — all opaque i8* pointers
        if (typeName == "audio_sound") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "audio_group") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }

        // mirror handle types
        if (typeName == "mirror_session") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "mirror_peer")    { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "mirror_event") {
            // Real struct for field access: {i8*(type), i8*(peer), i32(net_id)}
            llvm::StructType* t = llvm::StructType::getTypeByName(context, "mirror_event");
            if (t == nullptr) {
                t = llvm::StructType::create(context,
                    {llvm::Type::getInt8Ty(context)->getPointerTo(),
                     llvm::Type::getInt8Ty(context)->getPointerTo(),
                     llvm::Type::getInt32Ty(context)},
                    "mirror_event");
            }
            return t;
        }
        if (typeName == "rpc_event") { return rpcEventType(); }

        // ui types
        if (typeName == "ui_font") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "ui_slider_style")   { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "ui_button_style")   { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "ui_label_style")    { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "ui_progress_style") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "ui_panel_style")    { return llvm::Type::getInt8Ty(context)->getPointerTo(); }
        if (typeName == "ui_style") {
            // AimlUIStyle: {i32×5, f32×6, f32(padding_x), i8*, f32×3, f32(_pad2)} — 17 fields, 72 bytes
            auto* const i8p  = llvm::Type::getInt8Ty(context)->getPointerTo();
            auto* const i32t = llvm::Type::getInt32Ty(context);
            auto* const f32t = llvm::Type::getFloatTy(context);
            llvm::StructType* t = llvm::StructType::getTypeByName(context, "ui_style");
            if (t == nullptr) { t = llvm::StructType::create(context,
                {i32t, i32t, i32t, i32t, i32t,         /* color..border_color  [0-4] */
                 f32t, f32t, f32t, f32t, f32t, f32t,    /* font_size..opacity   [5-10] */
                 f32t,                                   /* padding_x            [11] */
                 i8p,                                    /* font                 [12] */
                 f32t, f32t, f32t,                       /* padding_y,size_w,size_h [13-15] */
                 f32t},                                  /* _pad2                [16] */
                "ui_style"); }
            return t;
        }

        // thread_handle: pointer to { i64 tid, i8 joined, i8 detached }
        if (typeName == "thread_handle") {
            llvm::StructType* handleTy = llvm::StructType::getTypeByName(context, "thread_handle");
            if (handleTy == nullptr) {
                handleTy = llvm::StructType::create(context,
                    {llvm::Type::getInt64Ty(context),
                     llvm::Type::getInt8Ty(context),
                     llvm::Type::getInt8Ty(context)},
                    "thread_handle");
            }
            return handleTy->getPointerTo();
        }

        // lock: pointer to heap-allocated pthread_mutex_t (opaque i8*)
        if (typeName == "lock") { return llvm::Type::getInt8Ty(context)->getPointerTo(); }

        // chan<T>: pointer to heap-allocated channel struct (opaque i8*)
        if (typeName.rfind("chan<", 0) == 0 && typeName.back() == '>') {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }
        // hashmap<K:V>: pointer to a refcounted runtime hash table (spec/69, hashmap_runtime.cpp)
        if (typeName.size() > 9 && typeName.rfind("hashmap<", 0) == 0 && typeName.back() == '>') {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }

        // db types: all opaque i8* pointers to heap-allocated C++ structs
        if (typeName.rfind("Store<", 0) == 0 && typeName.back() == '>') {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }
        if (typeName.rfind("Kv<", 0) == 0 && typeName.back() == '>') {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }
        if (typeName.rfind("TimeSeries<", 0) == 0 && typeName.back() == '>') {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }
        if (typeName == "VecStore") {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }

        if (typeName == "JsonStyle") {
            llvm::StructType* t = llvm::StructType::getTypeByName(context, "JsonStyle");
            if (t == nullptr) { t = llvm::StructType::create(context, {llvm::Type::getInt32Ty(context), llvm::PointerType::get(context, 0), llvm::PointerType::get(context, 0), llvm::Type::getInt32Ty(context), llvm::Type::getInt32Ty(context)}, "JsonStyle"); }
            return t;
        }

        // Code: pointer to heap-allocated __aiml_code_t (opaque i8*)
        if (typeName == "Code") {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }

        // spec/62 §13.5: composable pipelines — opaque handles as well.
        // The structure grows (steps, axes), so no struct carries it.
        if (typeName == "step" || typeName == "stage" || typeName == "pipeline") {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }

        // spec/29_2 §14a: the context as a value — a handle on a live
        // compiler instance.  Opaque for the same reason: what lies behind it
        // belongs to the compiler, not to the program that uses it.
        if (typeName == "ctx_handle") {
            return llvm::Type::getInt8Ty(context)->getPointerTo();
        }

        // Report only ONCE per name: the same unknown type typically shows up
        // several times in a file (decl, argument, return).
        if (unknownTypeNames.count(typeName) == 0U) {
            unknownTypeNames.insert(typeName);
            LOG_ERROR(fmtLoc() + "Unknown Type: '" + typeName + "'");
        }
        return llvm::Type::getInt32Ty(context); // substitute, so that things carry on
    }

    // Helper to declare external C functions
    llvm::Function* getFunction(const std::string& name, llvm::Type* retTy, const std::vector<llvm::Type*>& args, bool varArgs = false) {
        llvm::Function* func = module().getFunction(name);
        if (func == nullptr) {
            llvm::FunctionType* const funcTy = llvm::FunctionType::get(retTy, args, varArgs);
            func = llvm::Function::Create(funcTy, llvm::Function::ExternalLinkage, name, module());
        }
        return func;
    }
};

namespace AIML { namespace AST {
// spec/61 §9.3: unwind destination for a call/throw at the current point (defined in ast_compiler_stmt.cpp).
llvm::BasicBlock* aimlUnwindDest(CompilerContext& ctx, bool userCallee);
void aimlTrackStringTemp(CompilerContext& ctx, llvm::Value* value);
// Throw a builtin exception `excClass` with message `msgPtr` when `cond` (i1) holds;
// the builder continues in the not-taken path (builtin_registry.cpp).
void aimlEmitThrowIf(CompilerContext& ctx, llvm::Value* cond, const std::string& excClass,
                     llvm::Value* msgPtr);
bool aimlModelIsMoveOnly(CompilerContext& ctx, const std::string& className);
} }
