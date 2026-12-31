#include "src/sys/float_types.h"
#include "src/sys/rt_libc.h"  // C library access goes through aiml::rt
#include "src/sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "src/sys/log_runtime.h"
#include "compiler.h"
#include "src/core/clearance_flow.h"
#include "src/core/llvm_compat.h"
#include "src/core/clearance_writedown.h"
#include "src/core/pipeline_expand.h"
#include "src/core/build_defines.h"
#include "src/core/obfuscate.h"
#include "src/core/optimize.h"
#include "src/core/compile_lock.h"
#include "src/core/import_jobs.h"
#include "exec_impl.h"
#include "src/core/builtin_registry.h"
#include "src/core/asset_scanner.h"
#include "src/core/jit_symbol.h"
#include "src/core/venv.h"
#include "src/sys/asset_runtime.h"
#include "src/sys/asset_lease_runtime.h"
#include <array>
#include <chrono>
#include <iostream>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <yaml-cpp/yaml.h>
#include <sys/time.h>
#include <unistd.h>
#include <dlfcn.h>
#include "src/sys/time_runtime.h"
#include "src/sys/process_runtime.h"
#include "src/sys/mem_runtime.h"
#include "src/sys/lock_runtime.h"
#include "src/core/path_runtime.h"
#include "src/sys/yaml_runtime.h"
#include "src/sys/json_read_runtime.h"
#include "src/sys/string_runtime.h"
#include "src/sys/net_runtime.h"
#include "src/sys/tls_runtime.h"
#include "src/sys/ws_runtime.h"
#include "src/sys/db_runtime.h"
#include "src/sys/db_tx_runtime.h"
#include "src/sys/http_runtime.h"
#include "src/sys/math_runtime.h"
#include "src/sys/hash_runtime.h"
#include "src/sys/identity_runtime.h"
#include "src/sys/storage_runtime.h"
#include "src/sys/compress_runtime.h"
#include "src/sys/zim_runtime.h"
#include "src/sys/gltf_runtime.h"
#include "src/sys/gl_runtime.h"
#include "src/sys/engine_runtime.h"
#include "src/sys/prefab_runtime.h"
#include "src/sys/input_runtime.h"
#include "src/sys/audio_runtime.h"
#include "src/sys/mirror_runtime.h"
#include "src/sys/ai_runtime.h"
#include "src/sys/ui_runtime.h"
#include "src/sys/trace_runtime.h"
#include "src/sys/mem_diff_runtime.h"
#include "src/sys/tensor_runtime.h"
#include "src/sys/arg_dump_runtime.h"
#include "src/sys/binary_io_runtime.h"
#include "src/core/package_table.h"

// LLVM includes
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/ExecutionEngine/ExecutionEngine.h>
#include <llvm/ExecutionEngine/GenericValue.h>
#include <llvm/ExecutionEngine/MCJIT.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Support/DynamicLibrary.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/IR/Verifier.h>
#include <optional>

// Core compiler headers (pulled up so CompilerContext is available in
// the constructor, destructor and all methods below)
#include "src/core/context.h"
#include "src/core/ir_generator.h"
#include "src/core/ast_builder.h"
#include "src/core/ast_compiler.h"
#include <unordered_set>
#include <set>
#include <llvm/Support/SHA256.h>
#include <llvm/ADT/StringExtras.h>

namespace {

// Per-file structural limit: how many top-level model/class/interface
// declarations are allowed in a single AIML source file.  Forces module
// splitting at the declaration-level instead of the file-line-level alone.

// Effective lines: ignores pure comment lines (`# ...`) and
// completely empty lines.  Documentation is free, the limit only counts code.
// A line with code + trailing comment (`set: [x, 1]  # note`) is
// counted — that is code.
int32_t countFileLines(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) { return -1; }
    int32_t lines = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        const size_t first = line.find_first_not_of(" \t");
        // An empty line or a comment alone does not count.
        if ((first != std::string::npos) && (line[first] != '#')) { lines++; }
    }
    return lines;
}

std::string canonicalizeDiagPath(const std::string& path);

// Count top-level `- model:` / `- class:` / `- interface:` declarations
// in a raw AIML YAML file.  We do NOT parse YAML — we scan line-prefix
// patterns, which is robust enough because top-level list items always
// start at column 0 with "- " followed by the keyword.
// Returns {n_models, n_classes, n_interfaces}.
struct DeclCounts { int32_t models = 0; int32_t classes = 0; int32_t interfaces = 0; };
DeclCounts countTopLevelDeclsInFile(const std::string& path) {
    DeclCounts c;
    std::ifstream in(path);
    if (!in.is_open()) { return c; }
    std::string line;
    while (std::getline(in, line)) {
        // Strip CR for CRLF files.
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        // Top-level YAML list items start at column 0.  Indented items
        // (members, methods within a class) are skipped automatically.
        if (line.rfind("- model:",     0) == 0) { c.models++; }
        else if (line.rfind("- class:",     0) == 0) { c.classes++; }
        else if (line.rfind("- interface:", 0) == 0) { c.interfaces++; }
        else { /* not a top-level declaration */ }
    }
    return c;
}

/// True if the file's first ~20 lines carry a comment opting out of the static
/// architecture checks.  Any of these markers works:
///   # static-check: off
///   # static-check: relaxed
///   # Requires: library
/// Library files are imported by other tests and can genuinely exceed the
/// per-file type cap.
static bool fileOptsOutOfStaticChecks(const std::string& path) {
    std::ifstream in(path);
    if (!in) { return false; }
    std::string line;
    int32_t scanned = 0;
    while (scanned < 20 && std::getline(in, line)) {
        ++scanned;
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        // Strip leading whitespace.
        const size_t s = line.find_first_not_of(" \t");
        if (s != std::string::npos) {
            std::string rest = line.substr(s);
            if (rest.rfind("# static-check: off",     0) == 0) { return true; }
            if (rest.rfind("# static-check: relaxed", 0) == 0) { return true; }
            if (rest.rfind("# Requires: library",     0) == 0) { return true; }
        }
    }
    return false;
}

void logAimlDeclCountDiagnostic(const std::string& path) {
    constexpr int32_t kAimlMaxModelsPerFile = 3;
    static std::mutex s_mu;
    static std::unordered_set<std::string> s_seen;
    {
        std::lock_guard<std::mutex> lk(s_mu);
        if (!s_seen.insert(canonicalizeDiagPath(path)).second) { return; }
    }
    if (fileOptsOutOfStaticChecks(path)) { return; }
    DeclCounts c = countTopLevelDeclsInFile(path);
    const int32_t total = c.models + c.classes + c.interfaces;
    if (total > kAimlMaxModelsPerFile) {
        LOG_ERROR(path + ": file declares " + std::to_string(total) +
                  " top-level types (" + std::to_string(c.models) + " model, " +
                  std::to_string(c.classes) + " class, " +
                  std::to_string(c.interfaces) + " interface). " +
                  "Maximum is " + std::to_string(kAimlMaxModelsPerFile) +
                  "; split this file into smaller modules. (spec/49 §14)");
    }
}

// Helpers for the "main composes external class" rule (3+ project files).
// We do a raw text scan instead of an AST walk to keep this independent
// of compile passes.  Top-level `- class:` blocks have their `name: X` on
// the next non-empty line at column 4 (YAML two-space indent applied to
// list item).  Same shape for `- model:` and `- interface:`.

struct TopLevelDecl { std::string name; std::string kind; }; // kind = class|model|interface|classgroup
std::vector<TopLevelDecl> scanTopLevelDecls(const std::string& path) {
    std::vector<TopLevelDecl> out;
    std::ifstream in(path);
    if (!in.is_open()) { return out; }
    std::string line;
    std::string pendingKind;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        if (line.rfind("- model:",      0) == 0) { pendingKind = "model"; }
        else if (line.rfind("- class:",      0) == 0) { pendingKind = "class"; }
        else if (line.rfind("- interface:",  0) == 0) { pendingKind = "interface"; }
        // A classgroup synthesizes a container class of the group's name; a
        // `{new: <Group>}` from another file is external composition (spec/58).
        else if (line.rfind("- classgroup:", 0) == 0) { pendingKind = "classgroup"; }
        else if (!pendingKind.empty()) {
            // Look for "name: X" (any indent — usually 4 spaces).
            const auto pos = line.find("name:");
            if (pos != std::string::npos) {
                size_t i = pos + 5;
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) { i++; }
                std::string name;
                while (i < line.size() && (aiml::ascii_isalnum(static_cast<unsigned char>(line[i])) != 0 || line[i] == '_')) {
                    name += line[i]; ++i;
                }
                if (!name.empty()) { out.push_back({name, pendingKind}); }
                pendingKind.clear();
            } else if (!line.empty() && line[0] != ' ' && line[0] != '\t' && line[0] != '#') {
                // Next top-level item arrived without `name:` — bail.
                pendingKind.clear();
            } else {
                // No other case.
            }
        } else {
            // Not a declaration line.
        }
    }
    return out;
}

// Look for `- def:` ... `name: main` pattern in raw text.  Returns true
// if the file declares a top-level `main` function.
bool fileDeclaresMain(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) { return false; }
    std::string line;
    bool inDef = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        if (line.rfind("- def:", 0) == 0) { inDef = true; }
        else if (inDef) {
            const auto pos = line.find("name:");
            if (pos != std::string::npos) {
                size_t i = pos + 5;
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) { i++; }
                std::string name;
                while (i < line.size() && (aiml::ascii_isalnum(static_cast<unsigned char>(line[i])) != 0 || line[i] == '_')) {
                    name += line[i]; ++i;
                }
                if (name == "main") { return true; }
                inDef = false;
            } else if (!line.empty() && line[0] != ' ' && line[0] != '\t' && line[0] != '#') {
                inDef = false;
            } else {
                // No other case.
            }
        } else {
            // Not a declaration line.
        }
    }
    return false;
}

// Collect all class names instantiated via `{ new: ClassName }` in the
// given file.  We grep for the substring "new:" and read the following
// identifier — that's the class name being instantiated.
std::set<std::string> findNewExprClassNames(const std::string& path) {
    std::set<std::string> out;
    std::ifstream in(path);
    std::set<std::string> ret_val{};
    if (!in.is_open()) {
        ret_val = std::move(out);
    } else {
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') { line.pop_back(); }
            size_t pos = line.find("new:");
            while (pos != std::string::npos) {
                size_t i = pos + 4;
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) { i++; }
                std::string name;
                // Read a (possibly fully qualified) class name: `Holder` or
                // `demo.lib.Holder`.  Classes are declared by their short name, so
                // a qualified instantiation is recorded under its last segment.
                while (i < line.size() && (aiml::ascii_isalnum(static_cast<unsigned char>(line[i])) != 0 || line[i] == '_' || line[i] == '.')) {
                    name += line[i]; ++i;
                }
                while (!name.empty() && name.back() == '.') { name.pop_back(); }
                const size_t lastDot = name.rfind('.');
                if (lastDot != std::string::npos) { name = name.substr(lastDot + 1); }
                if (!name.empty()) { out.insert(name); }
                pos = line.find("new:", pos + 4);
            }
        }
        ret_val = std::move(out);
    }
    return ret_val;
}

void logMainComposesExternalClassDiagnostic(
        const std::string& entryFile,
        const std::vector<std::string>& importedFiles)
{
    const size_t projectFileCount = 1 + importedFiles.size();
    if (projectFileCount < 3) { return; }
    if (fileOptsOutOfStaticChecks(entryFile)) { return; }

    if (!fileDeclaresMain(entryFile)) {
        LOG_ERROR(entryFile + ": project spans " + std::to_string(projectFileCount) +
                  " AIML files but does not declare a `main` function. " +
                  "Projects with 3+ files must use a `main` entry point.");
        return;
    }

    // Build {className -> sourceFile} for class declarations across all files.
    std::map<std::string, std::string> classToFile;
    auto absorb = [&](const std::string& f) {
        for (auto& d : scanTopLevelDecls(f)) {
            if (d.kind == "class" || d.kind == "classgroup") { classToFile[d.name] = f; }
        }
    };
    absorb(entryFile);
    for (const auto& f : importedFiles) { absorb(f); }

    // Find all `new: X` in the entry file.
    auto news = findNewExprClassNames(entryFile);
    std::string entryCanonical = canonicalizeDiagPath(entryFile);
    bool composedExternal = false;
    for (const auto& cls : news) {
        auto it = classToFile.find(cls);
        if (it == classToFile.end()) { continue; }
        if (canonicalizeDiagPath(it->second) != entryCanonical) {
            composedExternal = true;
            break;
        }
    }
    if (!composedExternal) {
        LOG_ERROR(entryFile + ": project spans " + std::to_string(projectFileCount) +
                  " AIML files; `main` must instantiate at least one class " +
                  "declared in another file. Without external composition the " +
                  "extra files are dead weight — split the entry point and " +
                  "wire it from a separate module.");
    }
}

std::string canonicalizeDiagPath(const std::string& path) {
    try {
        return std::filesystem::weakly_canonical(path).string();
    } catch (...) {
        return path;
    }
}

bool emitAimlDiagOnce(const std::string& key) {
    static std::mutex s_mu;
    static std::unordered_set<std::string> s_seen;
    std::lock_guard<std::mutex> lk(s_mu);
    return s_seen.insert(key).second;
}

void logAimlFileSizeDiagnostic(const std::string& path,
                               std::unordered_set<std::string>* = nullptr) {
    constexpr int32_t kAimlFileWarningLines = 1000;
    constexpr int32_t kAimlFileErrorLines = 1500;
    static std::mutex s_mu;
    static std::unordered_set<std::string> s_seen;
    {
        std::lock_guard<std::mutex> lk(s_mu);
        if (!s_seen.insert(canonicalizeDiagPath(path)).second) { return; }
    }
    const int32_t lines = countFileLines(path);
    if (lines < 0) { return; }
    if (lines >= kAimlFileErrorLines) {
        LOG_ERROR(path + ": AIML file too large (" + std::to_string(lines) +
                  " lines). Maximum is 1499 lines; 1500+ is a hard error. (spec/49 §3)");
    } else if (lines >= kAimlFileWarningLines) {
        LOG_WARNING(path + ": AIML file large (" + std::to_string(lines) +
                    " lines). 1000+ lines should be split. (spec/49 §3)");
    } else {
        // No other case.
    }
}

int32_t maxStmtSourceLine(const AIML::AST::Stmt* stmt);

int32_t maxBlockSourceLine(const AIML::AST::BlockStmt* block) {
    int32_t ret_val = -1;
    if (block != nullptr) {
        int32_t maxLine = block->sourceLine;
        for (const auto& stmt : block->statements) {
            maxLine = std::max(maxLine, maxStmtSourceLine(stmt.get()));
        }
        ret_val = maxLine;
    }
    return ret_val;
}

int32_t maxStmtSourceLine(const AIML::AST::Stmt* stmt) {
    int32_t ret_val = -1;
    if (stmt != nullptr) {
        int32_t maxLine = stmt->sourceLine;
        if (const auto ifStmt = dynamic_cast<const AIML::AST::IfStmt*>(stmt); ifStmt != nullptr) {
            maxLine = std::max(maxLine, maxBlockSourceLine(ifStmt->thenBranch.get()));
            maxLine = std::max(maxLine, maxBlockSourceLine(ifStmt->elseBranch.get()));
        } else if (const auto whileStmt = dynamic_cast<const AIML::AST::WhileStmt*>(stmt); whileStmt != nullptr) {
            maxLine = std::max(maxLine, maxBlockSourceLine(whileStmt->body.get()));
        } else if (const auto tryStmt = dynamic_cast<const AIML::AST::TryStmt*>(stmt); tryStmt != nullptr) {
            maxLine = std::max(maxLine, maxBlockSourceLine(tryStmt->tryBlock.get()));
            for (auto* cb : tryStmt->catchBodies()) {
                maxLine = std::max(maxLine, maxBlockSourceLine(cb));
            }
        } else {
            // No other case.
        }
        ret_val = maxLine;
    }
    return ret_val;
}

// Count code lines (no pure comments, no empty ones) in the range
// [startLine, endLine] of a file, inclusive.  Mirror image of
// countFileLines, but for a subrange.  If the file is missing → raw span.
int32_t countCodeLinesInRange(const std::string& path, int32_t startLine, int32_t endLine) {
    std::ifstream in(path);
    if (!in.is_open()) { return endLine - startLine + 1; }
    int32_t curLine = 0;
    int32_t count = 0;
    std::string line;
    while (std::getline(in, line)) {
        ++curLine;
        if (curLine > endLine) { break; }
        if (curLine >= startLine) {
            if (!line.empty() && line.back() == '\r') { line.pop_back(); }
            const size_t first = line.find_first_not_of(" \t");
            // An empty line or a comment alone does not count.
            if ((first != std::string::npos) && (line[first] != '#')) { ++count; }
        }
    }
    return count;
}

void logAimlFunctionSizeDiagnostic(const std::string& path, const AIML::AST::FunctionDecl* func) {
    constexpr int32_t kAimlFunctionErrorLines = 301;
    if (func == nullptr || func->sourceLine <= 0 || !func->body) { return; }
    // Respect static_off: ["lines"] — skip line-count check for this function
    for (const auto& opt : func->staticOff) {
        if (opt == "lines") { return; }
    }
    int32_t endLine = maxBlockSourceLine(func->body.get());
    if (endLine < func->sourceLine) { endLine = func->sourceLine; }
    const int32_t lines = countCodeLinesInRange(path, func->sourceLine, endLine);
    if (lines >= kAimlFunctionErrorLines) {
        std::string key = "fn_lines|" + canonicalizeDiagPath(path) + "|" +
                          std::to_string(func->sourceLine) + "|" + func->name;
        if (!emitAimlDiagOnce(key)) { return; }
        LOG_ERROR(path + ":" + std::to_string(func->sourceLine) +
                  ": AIML function '" + func->name + "' too large (" +
                  std::to_string(lines) +
                  " lines). Maximum is 300 lines; 301+ is a hard error.");
    }
}

void logAimlFunctionArgCountDiagnostic(const std::string& path, const AIML::AST::FunctionDecl* func) {
    constexpr int32_t kAimlFunctionMaxArgs = 5;
    if (func == nullptr || func->sourceLine <= 0) { return; }
    for (const auto& opt : func->staticOff) {
        if (opt == "args") { return; }
    }
    const int32_t argc = static_cast<int>(func->args.size());
    if (argc > kAimlFunctionMaxArgs) {
        std::string key = "fn_args|" + canonicalizeDiagPath(path) + "|" +
                          std::to_string(func->sourceLine) + "|" + func->name;
        if (!emitAimlDiagOnce(key)) { return; }
        LOG_ERROR(path + ":" + std::to_string(func->sourceLine) +
                  ": AIML function '" + func->name + "' has too many arguments (" +
                  std::to_string(argc) + "). Maximum is " +
                  std::to_string(kAimlFunctionMaxArgs) +
                  ". Use class/model-based programming to group related state and behavior.");
    }
}

}

namespace {
// Makes the symbols of the running process visible to the JIT (the aiml runtime).
// Without them every runtime call fails to resolve, so a failure is reported.
void loadHostSymbols() {
    std::string dlErr;
    if (llvm::sys::DynamicLibrary::LoadLibraryPermanently(nullptr, &dlErr)) {
        LOG_ERROR("JIT: the symbols of the running process could not be loaded: " + dlErr);
    }
}

// spec/70 §12: the target machine the `-O<n>` pipeline takes its cost model from —
// the same CPU, features and relocation model as every other output of aiml.
// Null (and an error) when the target is unknown.
std::unique_ptr<llvm::TargetMachine> outputTargetMachine(const std::string& triple, int32_t level) {
    std::string err;
    std::unique_ptr<llvm::TargetMachine> tm;
    const auto* const target = llvm::TargetRegistry::lookupTarget(aiml_llvm::triple(triple), err);
    if (target == nullptr) {
        LOG_ERROR("Target not found: " + err);
    } else {
        const llvm::TargetOptions opt;
        tm.reset(target->createTargetMachine(aiml_llvm::triple(triple), "generic", "", opt,
                                             std::optional<llvm::Reloc::Model>(llvm::Reloc::PIC_),
                                             std::nullopt, aiml::codeGenLevel(level)));
    }
    return tm;
}
}  // namespace

AIMLCompiler::AIMLCompiler() {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    context_ = std::make_unique<llvm::LLVMContext>();
    module_ = std::make_unique<llvm::Module>("AIML_Module", *context_);

    // Initialize Target
    // Both return true on failure; lookupTarget below then fails with its own message.
    bool init_failed = llvm::InitializeNativeTarget();
    if (!init_failed) { init_failed = llvm::InitializeNativeTargetAsmPrinter(); }
    if (init_failed) {
        LOG_ERROR("LLVM: the native target could not be initialised");
    }
    
    std::string error;
    auto targetTriple = llvm::sys::getDefaultTargetTriple();
    const auto target = llvm::TargetRegistry::lookupTarget(aiml_llvm::triple(targetTriple), error);
    
    if (target == nullptr) {
        LOG_ERROR("Failed to lookup target: " + error);
        return;
    }
    
    llvm::TargetOptions opt;
    auto rm = std::optional<llvm::Reloc::Model>(llvm::Reloc::PIC_);
    const auto targetMachine = target->createTargetMachine(aiml_llvm::triple(targetTriple), "generic", "", opt, rm);
    
    module_->setDataLayout(targetMachine->createDataLayout());
    module_->setTargetTriple(aiml_llvm::triple(targetTriple));
}

AIMLCompiler::~AIMLCompiler() {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // Destroy in reverse-construction order:
    // CompilerContext holds refs to module + builder → destroy first.
    delete static_cast<CompilerContext*>(compiler_ctx_);
    compiler_ctx_ = nullptr;
    delete static_cast<llvm::IRBuilder<>*>(builder_inst_);
    builder_inst_ = nullptr;
    // engine_ is only set by compileChunkAndGetAddress (hot-reload path).
    // The ExecutionEngine took ownership of module_ via std::move, so do NOT
    // delete module_ separately when engine_ is set.
    if (engine_ != nullptr) { delete engine_; engine_ = nullptr; }
}

const llvm::Module& AIMLCompiler::getModule() const {
    return *module_;
}

// ... (Functions compile, compileToObject, etc.)

// --prefab-report: format the merged wiring facts (tab-separated records
// D/I/S/C, see checkPrefabUsage) into a per-prefab report and print to stdout.
// The report is the deliverable, so it goes to std::cout, not the logger.
namespace {
static void printPrefabReport(const std::vector<std::string>& rawLines,
                              const std::string& entry,
                              const std::string& filter) {
    // Case-insensitive substring match (empty filter matches everything).
    auto icontains = [](const std::string& hay, const std::string& needle) -> bool {
        if (needle.empty()) { return true; }
        auto lower = [](std::string s) { for (char& c : s) { c = static_cast<char>(aiml::ascii_tolower(static_cast<unsigned char>(c))); } return s; };
        return lower(hay).find(lower(needle)) != std::string::npos;
    };
    struct Child { std::string name; std::string type; std::string spawnTgt; std::string channel; std::string attrs; };
    struct PInfo {
        bool declared = false;
        bool drag = false;                       // whole-prefab draggable
        std::string declLoc;
        std::vector<Child> children;             // in declaration order
        std::vector<std::string> inst;           // engine.instantiate sites (roots)
        std::map<std::string, std::vector<std::string>> childAccess;  // set_* per child
        std::set<std::string> buttons;           // child names of type=button
    };
    auto split = [](const std::string& s) {
        std::vector<std::string> out; size_t i = 0;
        for (;;) {
            size_t t = s.find('\t', i);
            if (t == std::string::npos) { out.push_back(s.substr(i)); break; }
            out.push_back(s.substr(i, t - i)); i = t + 1;
        }
        return out;
    };
    auto trimLoc = [](std::string l) {           // fmtLoc yields "file:line: "
        while (!l.empty() && (l.back() == ' ' || l.back() == ':')) { l.pop_back(); }
        return l;
    };
    // Order-preserving dedup (diamond imports can merge a module twice) — keeps
    // child declaration order, which the recursive tree relies on.
    std::set<std::string> seenSet;
    std::vector<std::string> lines;
    for (const auto& l : rawLines) { if (seenSet.insert(l).second) { lines.push_back(l); } }
    std::map<std::string, PInfo> P;
    std::set<std::string> clicked;               // button names polled via child_clicked
    std::set<std::string> spawnTargets;          // every prefab named by a spawn/payload_spawn
    // Behavioral wiring (F/O records).
    struct FieldOp { std::string op; std::string bucket; std::string def; std::string arg0; };
    std::map<std::string, std::string> fieldPrefab;               // "class\tfield" -> prefab
    std::map<std::string, std::vector<FieldOp>> fieldOps;         // "class\tfield" -> ops
    std::map<std::string, std::vector<std::string>> prefabOwners; // prefab -> ["class\tfield", ...]
    // Collections (list<prefab_instance> fields): M declares, L binds element, T touches.
    struct Coll { std::string elem; std::set<std::string> touchedBy; };
    std::map<std::string, Coll> colls;                            // "class\tfield" (list only)
    std::map<std::string, std::vector<std::string>> prefabInColl; // prefab -> ["class.field", ...]
    std::map<std::string, std::set<std::string>> actions;         // "class\tdef" -> {net_* calls}
    std::map<std::string, std::set<std::string>> keyHandlers;     // key -> {"class\tdef"}
    for (const auto& line : lines) {
        auto f = split(line);
        if (f.empty()) { continue; }
        if      (f[0] == "D" && f.size() >= 3) { auto& p = P[f[1]]; p.declared = true; p.declLoc = trimLoc(f[2]); }
        else if (f[0] == "I" && f.size() >= 3) { P[f[1]].inst.push_back(trimLoc(f[2])); }
        else if (f[0] == "C" && f.size() >= 4) { P[f[1]].childAccess[f[2]].push_back(trimLoc(f[3])); }
        else if (f[0] == "B" && f.size() >= 3) { P[f[1]].buttons.insert(f[2]); }
        else if (f[0] == "G" && f.size() >= 3) { if (f[2] == "*") { P[f[1]].drag = true; } }
        else if (f[0] == "K" && f.size() >= 2) { clicked.insert(f[1]); }
        else if (f[0] == "F" && f.size() >= 4) {
            std::string key = f[1] + "\t" + f[2];
            fieldPrefab[key] = f[3];
            auto& own = prefabOwners[f[3]];
            if (std::find(own.begin(), own.end(), key) == own.end()) { own.push_back(key); }
        }
        else if (f[0] == "O" && f.size() >= 6) {
            FieldOp o; o.op = f[3]; o.bucket = f[4]; o.def = f[5]; o.arg0 = (f.size() >= 7) ? f[6] : "";
            fieldOps[f[1] + "\t" + f[2]].push_back(o);
        }
        else if (f[0] == "M" && f.size() >= 4) {                  // list<prefab_instance> member
            if (f[3] == "1") { colls[f[1] + "\t" + f[2]]; }           // ensure entry exists
        }
        else if (f[0] == "L" && f.size() >= 5) {                  // list push: element prefab
            std::string key = f[1] + "\t" + f[2];
            auto& c = colls[key];
            if (c.elem.empty()) { c.elem = f[3]; }
            c.touchedBy.insert(f[4]);
            std::string label = (f[1].empty() ? "" : f[1] + ".") + f[2];
            auto& v = prefabInColl[f[3]];
            if (std::find(v.begin(), v.end(), label) == v.end()) { v.push_back(label); }
        }
        else if (f[0] == "T" && f.size() >= 4) { colls[f[1] + "\t" + f[2]].touchedBy.insert(f[3]); }
        else if (f[0] == "N" && f.size() >= 4) { actions[f[1] + "\t" + f[2]].insert(f[3]); }
        else if (f[0] == "Y" && f.size() >= 4) { keyHandlers[f[3]].insert(f[1] + "\t" + f[2]); }
        else if (f[0] == "H" && f.size() >= 6) {
            Child c; c.name = f[2]; c.type = f[3]; c.spawnTgt = f[4]; c.channel = f[5];
            c.attrs = (f.size() >= 7) ? f[6] : "";
            if (!c.spawnTgt.empty()) { spawnTargets.insert(c.spawnTgt); }
            P[f[1]].children.push_back(std::move(c));
        } else {
            // No other case.
        }
    }
    // Helper: render the behavioral "driven by" block for a prefab into `os`.
    // Groups the operations on each owner field by bucket, then by driver method,
    // and appends completeness flags.  Returns nothing; prints indented lines.
    auto behavioralBlock = [&](std::ostringstream& out, const std::string& prefab) {
        auto oit = prefabOwners.find(prefab);
        if (oit == prefabOwners.end()) { return; }   // not held in a class field we could link
        static std::array<const char*, 6> order = {"create", "content", "gauge", "motion", "visibility", "interaction"};
        for (const std::string& key : oit->second) {
            size_t tab = key.find('\t');
            std::string cls = key.substr(0, tab);
            std::string fld = key.substr(tab + 1);
            out << "    owner: " << (cls.empty() ? "(global)" : cls) << "." << fld << "\n";
            auto fit = fieldOps.find(key);
            std::set<std::string> buckets;
            if (fit != fieldOps.end()) {
                for (auto& o : fit->second) { buckets.insert(o.bucket); }
            }
            for (const char* b : order) {
                if (buckets.count(b) == 0) { continue; }
                // collect defs -> ops for this bucket
                std::map<std::string, std::vector<std::string>> byDef;
                for (auto& o : fit->second) {
                    if (o.bucket == b) {
                        std::string t = o.op;
                        if (!o.arg0.empty()) { t += "(" + o.arg0 + ")"; }
                        auto& v = byDef[o.def.empty() ? "?" : o.def];
                        if (std::find(v.begin(), v.end(), t) == v.end()) { v.push_back(t); }
                    }
                }
                out << "      " << b << ": ";
                bool firstDef = true;
                for (auto& dv : byDef) {
                    if (!firstDef) { out << "; "; } firstDef = false;
                    out << dv.first << " (";
                    for (size_t i = 0; i < dv.second.size(); ++i) { out << dv.second[i]; if (i + 1 < dv.second.size()) { out << ", "; } }
                    out << ")";
                }
                out << "\n";
            }
            // ── completeness flags for this owner field (only high-confidence
            // ones; content is often set via a helper that takes the instance as
            // a parameter, which the field-op scan cannot attribute, so we do NOT
            // flag "no content" to avoid false positives). ──
            bool hasGauge = buckets.count("gauge");
            bool anyOp = (fit != fieldOps.end() && !fit->second.empty());
            bool hasBarChild = false;
            auto pit = P.find(prefab);
            if (pit != P.end()) {
                for (auto& c : pit->second.children) {
                    if (c.type == "bar") { hasBarChild = true; }
                }
            }
            if (!anyOp) {
                out << "      (!) created but never driven — no set_*/positioning on this field\n";
            }
            if (hasBarChild && !hasGauge) {
                out << "      (!) has a bar/gauge child but set_bar_* is never called on this field\n";
            }
        }
    };
    int32_t total = 0;
    int32_t reached = 0;
    int32_t dead = 0;
    for (auto& kv : P) {
        if (!kv.second.declared) { continue; }
        ++total;
        if (!kv.second.inst.empty() || spawnTargets.count(kv.first) != 0) { ++reached; } else { ++dead; }
    }
    std::ostringstream os;
    os << "\n===================== PREFAB WIRING TREE =====================\n";
    os << "entry:  " << entry << "\n";
    os << total << " declared  |  " << reached << " reached  |  " << dead << " DEAD\n";
    os << "(roots = engine.instantiate sites, grouped by scene/source; children\n";
    os << " recurse through spawn: / payload_spawn:)\n";
    os << "owner: = class field holding the instance; below it the methods that\n";
    os << " drive it, grouped by effect: content|gauge|motion|visibility|interaction.\n";
    os << " NB: content set via a helper (populate(inst, ...)) is not attributed to\n";
    os << " the field, so an empty 'content:' line is not proof of 'not wired'.\n";
    if (!filter.empty()) {
        os << "focused on scene: \"" << filter << "\" (roots by instantiate source; "
              "collections by class; actions shown in full)\n";
    }

    // Scene index (navigation): each instantiate source with its root count.
    {
        std::map<std::string, int> sceneCount;
        for (auto& kv : P) { if (kv.second.declared && !kv.second.inst.empty()) { sceneCount[kv.second.inst.front()]++; } }
        os << "\nscenes (use --prefab-report=<substr> to focus one):\n";
        for (auto& sc : sceneCount) {
            os << "  " << (icontains(sc.first, filter) ? "* " : "  ") << sc.first
               << "   (" << sc.second << " roots)\n";
        }
    }

    // Recursive child renderer.  `vis` guards against spawn cycles.
    std::function<void(const std::string&, const std::string&, std::set<std::string>&)> tree;
    tree = [&](const std::string& pf, const std::string& prefix, std::set<std::string>& vis) {
        auto it = P.find(pf);
        if (it == P.end()) { return; }
        auto& kids = it->second.children;
        for (size_t i = 0; i < kids.size(); ++i) {
            const Child& c = kids[i];
            bool last = (i + 1 == kids.size());
            os << prefix << (last ? "\\-- " : "|-- ") << c.name << " (" << c.type << ")";
            if (c.type == "button") {
                os << (clicked.count(c.name) != 0 ? "  [click]" : "  [click: NO HANDLER]");
            }
            if (it->second.childAccess.count(c.name) != 0) { os << "  [set_*]"; }
            if (!c.attrs.empty()) { os << "  " << c.attrs; }
            os << "\n";
            std::string deep = prefix + (last ? "    " : "|   ");
            if (!c.spawnTgt.empty()) {
                if (vis.count(c.spawnTgt) != 0) {
                    os << deep << "\\-> " << c.spawnTgt << "  (" << c.channel << ", recursion cut)\n";
                } else if (P.count(c.spawnTgt) != 0 && P[c.spawnTgt].declared) {
                    os << deep << "\\-> " << c.spawnTgt << "  (" << c.channel << ")   ["
                       << P[c.spawnTgt].declLoc << "]\n";
                    vis.insert(c.spawnTgt);
                    tree(c.spawnTgt, deep + "    ", vis);
                    vis.erase(c.spawnTgt);
                } else {
                    os << deep << "\\-> " << c.spawnTgt << "  (" << c.channel
                       << ", NOT declared in this build)\n";
                }
            }
        }
    };

    // Roots grouped BY SCENE — as (instantiate-site, root) pairs across ALL of a
    // root's instantiate sites, so a prefab used in several screens (e.g. CardFull
    // in the board AND the card editor) appears under each.  A scene filter keeps
    // only the sites whose source matches; because every field-owned prefab is
    // instantiated in its owner class's source, a source substring like "board"
    // captures the whole scene without needing a separate class match.
    std::set<std::pair<std::string, std::string>> sceneRoots;   // (site, root)
    for (auto& kv : P) {
        if (kv.second.declared) {
            for (auto& s : kv.second.inst) { sceneRoots.insert({s, kv.first}); }
        }
    }
    std::string curSite;
    for (const auto& pr : sceneRoots) {
        const std::string& site = pr.first;
        const std::string& r = pr.second;
        if (!filter.empty() && !icontains(site, filter)) { continue; }
        if (site != curSite) {
            curSite = site;
            os << "\n==== scene/source: " << site << " ====\n";
        }
        os << "\n# " << r;
        if (P[r].drag) { os << "  [draggable]"; }
        os << "   [" << P[r].declLoc << "]\n";
        behavioralBlock(os, r);
        auto cit = prefabInColl.find(r);
        if (cit != prefabInColl.end()) {
            os << "    in collection: ";
            for (size_t i = 0; i < cit->second.size(); ++i) { os << cit->second[i] << " [list]"; if (i + 1 < cit->second.size()) { os << ", "; } }
            os << "\n";
        }
        std::set<std::string> vis; vis.insert(r);
        tree(r, "", vis);
    }

    // ── Collections: list<prefab_instance> fields, their element prefab (if a
    // push binds one) and the methods that build/update them. ──
    if (!colls.empty()) {
        os << "\n==== COLLECTIONS (list<prefab_instance> fields) ====\n";
        for (auto& kv : colls) {
            const size_t tab = kv.first.find('\t');
            std::string cls = kv.first.substr(0, tab);
            std::string fld = kv.first.substr(tab + 1);
            if (!filter.empty() && !icontains(cls, filter)) { continue; }
            os << (cls.empty() ? "" : cls + ".") << fld << "   element: "
               << (kv.second.elem.empty() ? "? (filled via helper/param — not resolved)" : kv.second.elem)
               << "   touched by: ";
            bool first = true;
            for (auto& d : kv.second.touchedBy) { if (!first) { os << ", "; } first = false; os << d; }
            if (kv.second.touchedBy.empty()) { os << "(none)"; }
            os << "\n";
        }
    }

    // DEAD prefabs: declared, never instantiated AND never a spawn target.
    std::vector<std::string> deadList;
    for (auto& kv : P) {
        if (kv.second.declared && kv.second.inst.empty() && spawnTargets.count(kv.first) == 0) {
            deadList.push_back(kv.first);
        }
    }
    if (!deadList.empty()) {
        os << "\n==== DEAD (declared, never instantiated or spawned) ====\n";
        for (auto& d : deadList) { os << "# " << d << "   [" << P[d].declLoc << "]\n"; }
    }

    // ── Actions: which method fires which server RPC (net_*).  Surfaces the
    // functional wiring behind interactions (e.g. handle_drop / dispatch ->
    // net_play_card) that the structural tree alone cannot show. ──
    if (!actions.empty()) {
        os << "\n==== ACTIONS (server RPCs fired, by method) ====\n";
        // ACTIONS is a cross-cutting overview (server RPCs often live in a
        // dispatch class, not the scene class) — always shown in full, even under
        // a scene filter, so e.g. net_play_card is never hidden from a board view.
        for (auto& kv : actions) {
            const size_t tab = kv.first.find('\t');
            std::string cls = kv.first.substr(0, tab);
            std::string def = kv.first.substr(tab + 1);
            os << "  " << (cls.empty() ? "" : cls + ".") << def << "  ->  ";
            bool first = true;
            for (auto& n : kv.second) { if (!first) { os << ", "; } first = false; os << n; }
            os << "\n";
        }
    }

    // ── Key bindings: keyboard keys handled via input.key_pressed("<key>"),
    // and the method that reacts to each.  Filtered by class like collections
    // (keys are scene-local), so a scene focus shows only that scene's keys. ──
    if (!keyHandlers.empty()) {
        std::vector<std::pair<std::string, std::vector<std::string>>> rows;
        for (auto& kv : keyHandlers) {
            std::vector<std::string> hs;
            for (auto& h : kv.second) {
                const size_t tab = h.find('\t');
                std::string cls = h.substr(0, tab);
                std::string def = h.substr(tab + 1);
                if (!filter.empty() && !icontains(cls, filter)) { continue; }
                hs.push_back((cls.empty() ? "" : cls + ".") + def);
            }
            if (!hs.empty()) { rows.push_back({kv.first, hs}); }
        }
        if (!rows.empty()) {
            os << "\n==== KEY BINDINGS (input.key_pressed) ====\n";
            for (auto& r : rows) {
                os << "  \"" << r.first << "\""
                   << std::string(r.first.size() < 6 ? 6 - r.first.size() : 1, ' ') << "->  ";
                for (size_t i = 0; i < r.second.size(); ++i) { os << r.second[i]; if (i + 1 < r.second.size()) { os << ", "; } }
                os << "\n";
            }
        }
    }

    // ── Interaction summary: buttons and drag-and-drop across the build ──
    int32_t btnTotal = 0;
    int32_t btnUnwired = 0;
    int32_t dragPrefabs = 0;
    std::vector<std::string> unwired;   // "Prefab.button" never polled anywhere
    for (auto& kv : P) {
        if (!kv.second.declared) { continue; }
        if (kv.second.drag) { ++dragPrefabs; }
        for (auto& b : kv.second.buttons) {
            ++btnTotal;
            if (clicked.count(b) == 0) { ++btnUnwired; unwired.push_back(kv.first + "." + b); }
        }
    }
    os << "\n===================== INTERACTION SUMMARY ====================\n";
    os << "buttons: " << btnTotal << " total, " << btnUnwired
       << " with NO child_clicked handler anywhere\n";
    for (auto& u : unwired) { os << "    (!) " << u << "\n"; }
    os << "drag sources: " << dragPrefabs << " draggable prefab(s) "
          "(drop targets are handled imperatively in board logic)\n";
    os << "note: a button name polled via child_clicked anywhere counts as wired "
          "(names are not prefab-unique — heuristic; NEVER polled = definite dead button).\n";
    os << "=============================================================\n";
    std::cout << os.str() << std::endl;
}
}  // namespace

// ── installImportResolver ────────────────────────────────────────────────────
// The import callback for one compile: resolves the path (project-relative,
// upward from the importing file, or `@package/…` via the package table —
// spec/21 §3.1), parses the import's signatures into `ctx` and records it for
// the deferred .o compilation.  `memorySource`: the unit is in-memory source
// (compileFromString — sys.exec, ctx.load/exec); there only package imports are
// allowed at the top level.  Returns the list of imports to compile.
std::shared_ptr<std::vector<std::string>> AIMLCompiler::installImportResolver(
        CompilerContext& ctx,
        std::shared_ptr<std::unordered_set<std::string>> seenFileSizeDiagnostics,
        bool memorySource) {
    // Per-instance set: each compiler gets its own header-propagation guard.
    // Shared via shared_ptr so the lambda can capture by value.
    auto headerDone = std::make_shared<std::unordered_set<std::string>>();

    // Deferred import compilation: record paths during registerTypes, compile
    // to .o AFTER all types from all imports are known.
    auto deferredImports = std::make_shared<std::vector<std::string>>();

    // Per-run guard for the *parser* phase (not the .o cache; that uses
    // compiledKeys).  Shared via a member shared_ptr so sub-compilers within
    // the same top-level run reuse the dedup set (prevents exponential
    // re-parsing of diamond imports — the prior code used a process-wide
    // static set; this is the same idea but scoped to one compile root).
    auto parsedPaths = this->parsedPathsShared;
    ctx.resolveImportCallback = [this, &ctx, headerDone, deferredImports, parsedPaths, seenFileSizeDiagnostics, memorySource](const std::string& rawPath) {
        // Resolve relative imports: try cwd first (legacy behaviour),
        // then walk up from the importing file's directory looking for a
        // base where <base>/<rawPath> exists.  This makes "models/enums.aiml"
        // work whether the build is run from project root or from elsewhere.
        std::string path = rawPath;
        const bool fromMemory = ctx.currentSourceFile.empty() || ctx.currentSourceFile == "<memory>";
        if (aiml::packages::isPackageImport(rawPath)) {
            // spec/21 §3.1: `@name/…` — where the package lives says the package table.
            std::string err;
            if (!aiml::packages::resolve(rawPath, ctx.currentSourceFile, packageTable_, path, err)) {
                LOG_ERROR((fromMemory ? std::string("<memory>") : ctx.currentSourceFile) + ": " + err);
                return;
            }
            // Same relative spelling as a project file when the package lies under the
            // working directory (exodus derives side-object names from it).
            try {
                std::filesystem::path rel = std::filesystem::path(path).lexically_relative(std::filesystem::current_path());
                if (!rel.empty() && *rel.begin() != "..") { path = rel.string(); }
            } catch (...) {}
        } else if (memorySource && fromMemory) {
            // In-memory source has no place to be relative to — and in a host it is
            // often someone else's text (a submitted pipeline): a path import would
            // read any file of the host.  Only installed packages are reachable.
            LOG_ERROR("<memory>: import '" + rawPath + "': imports from in-memory source must name a package (@name/...) — spec/21 §3.1");
            return;
        } else if (!std::filesystem::exists(path) && !ctx.currentSourceFile.empty()) {
            try {
                std::filesystem::path cur =
                    std::filesystem::path(ctx.currentSourceFile).parent_path();
                while (true) {
                    std::filesystem::path candidate = cur / rawPath;
                    if (std::filesystem::exists(candidate)) {
                        path = candidate.string();
                        break;
                    }
                    if (cur.empty() || cur == cur.root_path()) { break; }
                    cur = cur.parent_path();
                }
            } catch (...) {}
            // Keep the relative spelling exodus derives side-object names from (see below) when the
            // file resolved from an absolute importer path lies under the working directory.
            try {
                std::filesystem::path abs = std::filesystem::weakly_canonical(path);
                std::filesystem::path cwd = std::filesystem::current_path();
                auto rel = abs.lexically_relative(cwd);
                if (!rel.empty() && *rel.begin() != "..") { path = rel.string(); }
            } catch (...) {}
        } else {
            // No other case.
        }

        // One file, one spelling: collapse "dir/../" and "./" lexically.  Without this a file
        // reached as "../src/exec/../format/f.aiml" and as "../src/format/f.aiml" was parsed once
        // (dedup below is canonical) but registered TWO lib-init names — the second never
        // defined: an undefined symbol at AOT link time, a call through null in the JIT.
        // lexically_normal keeps relative paths relative (exodus side-object names below).
        try {
            std::filesystem::path normal = std::filesystem::path(path).lexically_normal();
            if (!normal.empty()) { path = normal.string(); }
        } catch (...) {}

        // Normalize ONLY for dedup. Keep the original (resolved-but-not-canonical)
        // path string when pushing to deferredImports / using as the import path,
        // because exodus's directory scan derives the .o filename from the
        // sanitized form of this string and expects the relative-style spelling
        // (e.g. "client/board_layout.aiml" → "client_board_layout_aiml.o").
        std::string normPath;
        try { normPath = std::filesystem::weakly_canonical(path).string(); }
        catch (...) { normPath = path; }
        if (parsedPaths->insert(normPath).second) {
            deferredImports->push_back(path);
        }

        // Register the lib init function name (deterministic, based on path).
        // Must match the name generated in ast_compiler.cpp library mode.
        {
            std::string sanitized;
            for (char c : path) {
                sanitized += (aiml::ascii_isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_');
            }
            std::string libInitName = "__aiml_lib_init_" + sanitized;
            // A context (spec/29_2 §14a) initialises an import once, in the bundle that
            // first brought it — later bundles reach its symbols through the process.
            bool alreadyInContext = memorySource && ctx_imported_paths_.count(path) > 0;
            if (!alreadyInContext && std::find(ctx.libInitFuncNames.begin(), ctx.libInitFuncNames.end(), libInitName)
                == ctx.libInitFuncNames.end()) {
                ctx.libInitFuncNames.push_back(libInitName);
            }
        }

        // Per-instance guard: header-propagate into THIS context at most once per file.
        // Each sub-compiler gets its own headerDone set, so it always sees all imported types.
        if (headerDone->count(path) != 0) { return; }
        headerDone->insert(path);

        // Header-Only Mode for current compiler: Parse the import for signatures!
        std::string prevNs = ctx.currentNamespace;
        bool prevHeaderOnly = ctx.headerOnlyMode;
        ctx.headerOnlyMode = true;
        // Track the importing file for nested-import path resolution: while
        // we recursively process this import's own import directives, the
        // callback needs to walk up from THIS file, not the top-level entry.
        std::string prevSrcFile = ctx.currentSourceFile;
        ctx.currentSourceFile = path;

        AIML::AST::Builder subBuilder;
        subBuilder.sourceFile = path;          // location for parser messages
        std::ifstream fin(path);
        if (fin.is_open()) {
            try {
                logAimlFileSizeDiagnostic(path, seenFileSizeDiagnostics.get());
                logAimlDeclCountDiagnostic(path);
                // spec/72: the header read sees the same declarations as the import's
                // own compile — defines applied, `when:` chosen.
                std::stringstream rawImp;
                rawImp << fin.rdbuf();
                std::string impText;
                bool impChanged = false;
                if (!aiml::applyBuildConstants(rawImp.str(), path, impText, impChanged)) {
                    ctx.headerOnlyMode = prevHeaderOnly;
                    ctx.currentSourceFile = prevSrcFile;
                    ctx.currentNamespace = prevNs;
                    return;
                }
                std::istringstream impIn(impText);
                YAML::Parser parser(impIn);
                static_cast<void>(parser.HandleNextDocument(subBuilder));
                auto subProg = subBuilder.takeProgram();
                if (subProg) {
                    AIML::AST::Compiler subCompiler(ctx);
                    subCompiler.synthesizeRpcMethods(subProg.get());
                    subCompiler.synthesizeServices(subProg.get());   // spec/66 §3
                    subCompiler.registerTypes(subProg.get());
                    subCompiler.synthesizeServiceBodies(subProg.get());   // spec/66 §4.3
                    // spec/58 §11: synthesize any classgroup DEFINED in this
                    // imported file so its container + subclass TYPES are visible
                    // here.  This appends the synthesized ClassDecls to
                    // subProg->declarations; the loop below visitTopLevel's them in
                    // header-only mode (forward-declaring __ctor + group methods).
                    // Bodies are emitted only in the defining unit's own compile().
                    subCompiler.synthesizeImportedGroups(subProg.get());
                    for (const auto& decl : subProg->declarations) {
                        if (auto func = dynamic_cast<AIML::AST::FunctionDecl*>(decl.get()); func != nullptr) {
                            logAimlFunctionSizeDiagnostic(path, func);
                            logAimlFunctionArgCountDiagnostic(path, func);
                            subCompiler.visitFunction(func);
                        } else if (auto cls = dynamic_cast<AIML::AST::ClassDecl*>(decl.get()); cls != nullptr) {
                            // Register class method signatures (header-only
                            // mode will skip bodies in visitFunction).
                            subCompiler.visitTopLevel(cls);
                        } else if (auto mod = dynamic_cast<AIML::AST::ModelDecl*>(decl.get()); mod != nullptr) {
                            subCompiler.visitTopLevel(mod);
                        } else if (auto d = dynamic_cast<AIML::AST::DeclStmt*>(decl.get()); d != nullptr) {
                            // Extern decl matching ast_compiler.cpp Pass 1 naming:
                            // {extern: true} → plain __lib_<varName>
                            // otherwise      → file-qualified __lib_<sanitized_path>_<varName>
                            if (ctx.symbol_table.count(d->varName) != 0) { continue; }
                            // §5 storage-location invariance: a memV3 container global is a HANDLE —
                            // the defining unit declares it as a ptr slot (ast_compiler.cpp Pass 1).
                            // The consuming unit's EXTERN view MUST match: declare it ptr and mark the
                            // symbol is_byref_arg so reads deref the handle. Creating it with the inline
                            // container struct type here made the consumer read the handle pointer bits
                            // as {size,cap,data} → garbage len / empty map across a file boundary
                            // (mkp_math reading mkp_tables' global tables → strength 0 / INT_MAX).
                            bool memV3HandleGlobal = ctx.memV3 && ctx.isMemV3ContainerHandle(d->typeName);
                            AIML::IRType* ty = ctx.ir_gen->resolveType(d->typeName);
                            if (ty == nullptr && !memV3HandleGlobal) { continue; }
                            llvm::Type* llvmTy = memV3HandleGlobal
                                ? llvm::PointerType::get(ctx.context, 0)
                                : static_cast<llvm::Type*>(ctx.ir_gen->unwrapType(ty));
                            std::string symName;
                            if (d->is_extern) {
                                symName = "__lib_" + d->varName;
                            } else {
                                std::string importSuffix;
                                for (char c : path) { importSuffix += (aiml::ascii_isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_'); }
                                symName = "__lib_" + importSuffix + "_" + d->varName;
                            }
                            llvm::GlobalVariable* gv = ctx.module().getGlobalVariable(symName);
                            if (gv != nullptr && gv->getValueType() != llvmTy) {
                                // A prior reference created it with the wrong (inline struct) type.
                                gv->setName(symName + ".mismatch");
                                auto* fixed = new llvm::GlobalVariable(
                                    ctx.module(), llvmTy, false,
                                    llvm::GlobalValue::ExternalLinkage, nullptr, symName);
                                gv->replaceAllUsesWith(
                                    llvm::ConstantExpr::getBitCast(fixed, gv->getType()));
                                gv->eraseFromParent();
                                gv = fixed;
                            }
                            if (gv == nullptr) {
                                gv = new llvm::GlobalVariable(
                                    ctx.module(), llvmTy, false,
                                    llvm::GlobalValue::ExternalLinkage,
                                    nullptr,
                                    symName);
                            }
                            Symbol sym;
                            sym.ir_alloca_inst = ctx.ir_gen->wrap(static_cast<llvm::Value*>(gv));
                            sym.ir_type        = ctx.ir_gen->getPointerTy();
                            sym.ir_element_type = ty;
                            sym.typeName       = d->typeName;
                            sym.is_const       = d->is_const;
                            sym.is_volatile    = d->is_volatile;
                            if (memV3HandleGlobal) { sym.is_byref_arg = true; }
                            ctx.symbol_table[d->varName] = sym;
                        } else {
                            // No other case.
                        }
                    }
                    // spec/58 §11: keep this imported AST alive for the rest of
                    // the compilation — ctx.pendingGroupMethods holds raw pointers
                    // into it that mergeGroupMethods folds into their target group
                    // later (in the unit that also has the classgroup).
                    ctx.astKeepAlive.push_back(std::shared_ptr<void>(
                        subProg.release(),
                        [](void* p){ delete static_cast<AIML::AST::Program*>(p); }));
                }
            } catch (...) {
                LOG_ERROR(path + ": Failed to parse import signatures");
            }
        }
        ctx.currentNamespace = prevNs;
        ctx.headerOnlyMode = prevHeaderOnly;
        ctx.currentSourceFile = prevSrcFile;
    };
    return deferredImports;
}

// spec/04 "Quoting operator keys": for a bare operator key
// yaml-cpp only reports `unknown token` at the column of the character -- the author then looks for
// a YAML problem, although a quotation mark is missing.  The exception's mark points
// exactly at the character; with it the line can be fetched and the cause named.
// The search is purely lexical and also hits data in quotation marks -- that is
// harmless here, because it only explains a failure that is ALREADY certain.
namespace {
static std::string bareOpKeyHint(const std::string& filename, const YAML::Exception& e) {
    if (e.mark.line < 0) { return ""; }
    std::ifstream in(filename);
    if (!in) { return ""; }
    std::string line;
    for (int32_t i = 0; i <= e.mark.line && std::getline(in, line); ++i) {}
    std::string op = AIML::AST::bareOperatorKey(line);
    if (op.empty()) { return ""; }
    const size_t a = line.find_first_not_of(" \t");
    std::string gezeigt = (a == std::string::npos) ? line : line.substr(a);
    return " — line " + std::to_string(e.mark.line + 1) + " writes the operator key '"
           + op + "' bare: `" + gezeigt + "`.  A bare '" + op + "' is a YAML indicator"
           " character, not a key.  Quote it: { \"" + op + "\": [...] }"
           " (spec/04 \"Quoting operator keys\").";
}

// spec/70 §11.2 — one clock for all phase counters.  Milliseconds as double:
// rounding only happens on output, otherwise four short phases round down individually to
// 0 and the sum is smaller than the whole.
static float64_t phaseNowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace

// F70-90 — tab-separated on STDERR, because stdout belongs to the compiled program
// (and under --check to the diagnostics).  Under --parse-only the phases
// ir/emit do not exist, so they are not reported either: a 0 would be a
// claim about work that never ran.
void AIMLCompiler::reportPhaseTimes() const {
    if (phaseTimes) {
        auto rec = [](const char* name, double ms) {
            std::cerr << "phase\t" << name << '\t'
                      << static_cast<long long>((ms + 0.5)) << '\n';
        };
        rec("parse", phaseParseMs);
        rec("reparse", phaseReparseMs);
        if (!parseOnly) {
            rec("ir", phaseIrMs);
            rec("emit", phaseEmitMs);
        }
        rec("total", phaseTotalMs);
        std::cerr.flush();
    }
}

void AIMLCompiler::compile(const std::string& filename, const std::string& outputFilename) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    LOG_DEBUG("Compiling " + filename);
    // spec/72 F72-8: when the OUTERMOST compile ends (imports compile in nested ones), the
    // defines no file named are reported.
    static thread_local int32_t compileDepth = 0;
    struct DefinesGuard {
        DefinesGuard(const DefinesGuard&) = delete;
        DefinesGuard& operator=(const DefinesGuard&) = delete;
        DefinesGuard(DefinesGuard&&) = delete;
        DefinesGuard& operator=(DefinesGuard&&) = delete;
        int32_t& depth;
        explicit DefinesGuard(int& d) : depth(d) { ++depth; }
        ~DefinesGuard() { if (--depth == 0) { aiml::definesReportUnread(); } }
    } definesGuard{compileDepth};
    // §11.2: total covers the whole compile() duration, including work that belongs to no
    // phase (clearance flow, diagnostics, imports via sub-compilers).
    // As a guard, so that EVERY return path counts -- compile() has many.
    struct TotalGuard {
        TotalGuard() = default;
        TotalGuard(const TotalGuard&) = delete;
        TotalGuard& operator=(const TotalGuard&) = delete;
        TotalGuard(TotalGuard&&) = delete;
        TotalGuard& operator=(TotalGuard&&) = delete;
        float64_t started; float64_t& acc;
        ~TotalGuard() { acc += phaseNowMs() - started; }
    } totalGuard{phaseNowMs(), phaseTotalMs};
    // Asset Registry: scan roots once at the top of the compile.  Stored in
    // a singleton so builtin_registry can validate string-literal lookups and
    // the JIT-runtime can resolve stems via the same in-memory tables.
    // spec/68 F68-121: the venv the compiler belongs to adds the project's asset
    // package, <venv>/assets/<project> (`aiml venv asset install <project>`).
    {
        std::string roots = assetRootsStr;
        std::string venvAssets = aiml::venv::ownAssetRoot();
        if (!venvAssets.empty()) { roots += (roots.empty() ? "" : ",") + venvAssets; }
        AIML::AssetScanner::instance().scan(roots);
    }
    YAML::Node config;
    const float64_t phaseConfigStart = phaseNowMs();
    try {
        config = YAML::LoadFile(filename);
    } catch (const YAML::Exception& e) {
        // spec/49 F49-100: the exception's mark knows line AND column -- until now they
        // were only in the running text of e.what(), together with a
        // second file name, which broke the --check reader.
        std::string where = filename;
        if (e.mark.line >= 0) {
            where += ":" + std::to_string(e.mark.line + 1);
            if (e.mark.column >= 0) { where += ":" + std::to_string(e.mark.column + 1); }
        }
        LOG_ERROR(where + ": YAML parse error: " + e.msg
                  + bareOpKeyHint(filename, e));
        return;
    }
    phaseReparseMs += phaseNowMs() - phaseConfigStart;
    auto seenFileSizeDiagnostics = std::make_shared<std::unordered_set<std::string>>();
    logAimlFileSizeDiagnostic(filename, seenFileSizeDiagnostics.get());
    logAimlDeclCountDiagnostic(filename);

    // 1. (Legacy __aiml_init creation removed. AST::Compiler now handles it)

    // 2. Initialize Compiler Context — heap-allocated so it survives into jitRun()
    //    allowing aiml_exec_code to access the symbol table during JIT execution.
    delete static_cast<CompilerContext*>(compiler_ctx_);
    compiler_ctx_ = nullptr;
    delete static_cast<llvm::IRBuilder<>*>(builder_inst_);
    builder_inst_ = nullptr;

    builder_inst_ = new llvm::IRBuilder<>(*context_);
    auto& builder  = *static_cast<llvm::IRBuilder<>*>(builder_inst_);

    compiler_ctx_ = new CompilerContext(*context_, *module_, builder);
    CompilerContext& ctx = *static_cast<CompilerContext*>(compiler_ctx_);

    ctx.compilerPath = compilerPath;
    ctx.libraryMode = libraryMode;
    ctx.obfuscateLevel = obfuscateLevel; ctx.obfuscateSeed = obfuscateSeed; ctx.obfuscateDensity = obfuscateDensity;
    ctx.reportPrefabs = reportPrefabsMode;   // --prefab-report: collect wiring facts
    ctx.ir_gen = AIML::createLLVMGenerator(ctx);

    // Register builtins (classes, interfaces, namespace fns) BEFORE the
    // header-scan phase parses any user code.  Otherwise a
    // class header that says `implements: [mirror.RpcHandler]` fires
    // "unknown interface" during import registration — that early visit
    // runs registerTypes but never reaches the AST::Compiler::compile()
    // call that normally seeds builtins.
    registerBuiltins(ctx);

    // 3. Setup Globals: __argc, __argv for sys commands
    static_cast<void>(module_->getOrInsertGlobal("__argc", builder.getInt32Ty()));
    static_cast<void>(module_->getOrInsertGlobal("__argv", builder.getInt8Ty()->getPointerTo()->getPointerTo()));

    // Import resolution (spec/21 §2.1, packages §3.1) — shared with compileFromString.
    auto deferredImports = installImportResolver(ctx, seenFileSizeDiagnostics, /*memorySource=*/false);

    // 4. Parse YAML to AST & Compile (Two-Pass)
    AIML::AST::Builder astBuilder;
    astBuilder.sourceFile = filename;          // location for parser messages
    // ... and for the free helpers without a builder (spec/49 F49-100).  The old
    // value is restored on exit: an import parses recursively.
    const std::string prevParseFile = AIML::AST::currentParseFile();
    AIML::AST::setCurrentParseFile(filename);
    struct ParseFileGuard {
        ParseFileGuard() = default;
        ParseFileGuard(const ParseFileGuard&) = delete;
        ParseFileGuard& operator=(const ParseFileGuard&) = delete;
        ParseFileGuard(ParseFileGuard&&) = delete;
        ParseFileGuard& operator=(ParseFileGuard&&) = delete;
        std::string prev;
        ~ParseFileGuard() { AIML::AST::setCurrentParseFile(prev); }
    } parseFileGuard{prevParseFile};
    // spec/62 §13.5f: a declared pipeline is rewritten into the composed form
    // BEFORE compilation.  Only files that contain one
    // go through the rewrite — every other one takes the usual route
    // unchanged.
    std::string expandedSource;
    bool usedExpansion = false;
    try {
        std::ifstream probe(filename);
        if (probe.is_open()) {
            std::stringstream raw;
            raw << probe.rdbuf();
            std::string rawText = raw.str();
            // spec/72: defines and `when:` first — what they choose may be a pipeline.
            {
                std::string constText;
                bool constChanged = false;
                if (!aiml::applyBuildConstants(rawText, filename, constText, constChanged)) { return; }
                if (constChanged) {
                    rawText = std::move(constText);
                    expandedSource = rawText;
                    usedExpansion = true;
                }
            }
            if (aiml::sourceHasPipelineDecl(rawText)) {
                if (aiml::expandPipelineDeclarations(rawText, filename, expandedSource)) {
                    usedExpansion = true;
                } else {
                    LOG_ERROR(filename + ": the pipeline declaration could not be rewritten");
                    return;
                }
            }
            // spec/62 F62-27: ExeOptions, where the text names it.
            std::string withModels;
            if (aiml::injectBuiltinModels(usedExpansion ? expandedSource : rawText, withModels)) {
                expandedSource = std::move(withModels);
                usedExpansion  = true;
            }
        }
    } catch (const std::exception& e) {
        LOG_ERROR(filename + std::string(": pipeline rewrite: ") + e.what());
        return;
    }
    const float64_t phaseParseStart = phaseNowMs();
    try {
        if (usedExpansion) {
            std::istringstream ein(expandedSource);
            YAML::Parser parser(ein);
            static_cast<void>(parser.HandleNextDocument(astBuilder));
        } else {
            std::ifstream fin(filename);
            if (!fin.is_open()) {
                 LOG_ERROR(filename + ": Could not open file");
                 return;
            }
            YAML::Parser parser(fin);
            static_cast<void>(parser.HandleNextDocument(astBuilder));
        }

        auto programAST = astBuilder.takeProgram();
        aiml::foldConstantIfs(programAST.get());   // spec/72 F72-10
        phaseParseMs += phaseNowMs() - phaseParseStart;

        // --parse-only (spec/70 F70-91): the front-end pass ends here.
        // No types, no IR, no file.  The diagnostics of this pass
        // are in place and decide the return value in main.
        if (parseOnly) { return; }

        if (programAST) {
            // Assign sourceNode to each top-level declaration for sys.bundle.
            // Load the file as a YAML tree and zip entries with AST nodes.
            const float64_t phaseZipStart = phaseNowMs();
            try {
                YAML::Node rawSeq = usedExpansion ? YAML::Load(expandedSource)
                                                  : YAML::LoadFile(filename);
                if (rawSeq.IsSequence()) {
                    const size_t n = std::min(rawSeq.size(), programAST->declarations.size());
                    for (size_t i = 0; i < n; ++i) {
                        programAST->declarations[i]->sourceNode = rawSeq[i];
                    }
                }
            } catch (...) {}
            phaseReparseMs += phaseNowMs() - phaseZipStart;

            // spec/62 F62-27: the built-in ExeOptions is appended to the text (so its
            // lines do not shift the user's) but registered first, before any
            // signature names it.
            for (size_t hi = 0; hi < programAST->declarations.size(); ++hi) {
                auto* const md = dynamic_cast<AIML::AST::ModelDecl*>(programAST->declarations[hi].get());
                if (md != nullptr && md->name == "ExeOptions" && hi > 0) {
                    auto node = std::move(programAST->declarations[hi]);
                    programAST->declarations.erase(programAST->declarations.begin() + hi);
                    programAST->declarations.insert(programAST->declarations.begin(), std::move(node));
                    break;
                }
            }

            // Track current source file for log.* location injection (Spec 46)
            ctx.currentSourceFile = filename;

            const float64_t phaseIrStart = phaseNowMs();
            AIML::AST::Compiler astCompiler(ctx);

            // A unit sees exactly its own transitive import closure (spec/21 §2.1):
            // imported types/signatures arrive through its own import directives.
            astCompiler.synthesizeRpcMethods(programAST.get());
            astCompiler.synthesizeServices(programAST.get());        // spec/66 §3
            astCompiler.registerTypes(programAST.get());
            astCompiler.synthesizeServiceBodies(programAST.get());   // spec/66 §4.3

            for (const auto& decl : programAST->declarations) {
                if (const auto func = dynamic_cast<AIML::AST::FunctionDecl*>(decl.get()); func != nullptr) {
                    logAimlFunctionSizeDiagnostic(filename, func);
                    logAimlFunctionArgCountDiagnostic(filename, func);
                } else if (const auto cls = dynamic_cast<AIML::AST::ClassDecl*>(decl.get()); cls != nullptr) {
                    for (const auto& method : cls->methods) {
                        logAimlFunctionSizeDiagnostic(filename, method.get());
                        logAimlFunctionArgCountDiagnostic(filename, method.get());
                    }
                } else {
                    // No other case.
                }
            }

            // Pass 1.5: Compile deferred imports to .o files.
            // Now all types from ALL imports are registered in ctx, so
            // sub-compilers can resolve cross-import type references.
            this->resolveImports(*deferredImports);
            // Propagate linked objects accumulated during deferred compilation.
            for (const auto& obj : this->linkedObjects) {
                if (std::find(ctx.objectFilesToLink.begin(), ctx.objectFilesToLink.end(), obj)
                    == ctx.objectFilesToLink.end()) {
                    ctx.objectFilesToLink.push_back(obj);
                }
            }

            // Hard OOP rule: if a compile spans >= 3 AIML project files,
            // at least one real user class must exist somewhere in the project.
            // Builtins and models do not count: the point is to force behavior-
            // carrying object structure once a project grows beyond tiny size.
            if (!fileOptsOutOfStaticChecks(filename)) {
                const size_t projectFileCount = 1 + this->importedSourceFiles.size();
                size_t userClassCount = 0;
                for (const auto& [name, ci] : ctx.classes) {
                    if (!ci.isBuiltin && !ci.isModel) { ++userClassCount; }
                }
                if (projectFileCount >= 3 && userClassCount == 0) {
                    LOG_ERROR(filename + ": project spans " + std::to_string(projectFileCount) +
                              " AIML files but defines no class. Projects with 3+ files must define at least one class.");
                }
            }

            // Additional rule for 3+ file projects: the entry file must
            // expose a `main` function AND that function must instantiate
            // (via `{ new: ClassName }`) a class declared in a DIFFERENT
            // project file.  Without this the entry point is unnecessarily
            // monolithic and the extra files are not actually wired in.
            {
                std::vector<std::string> imports(this->importedSourceFiles.begin(),
                                                 this->importedSourceFiles.end());
                logMainComposesExternalClassDiagnostic(filename, imports);
            }

            // Pass 2: Full Code Generation
            astCompiler.compile(programAST.get());
            phaseIrMs += phaseNowMs() - phaseIrStart;
            // spec/65 F65-9 (opt-in, F65-17): privilege flow across the call edges.
            // Runs per compiled file; edges ACROSS files are not yet
            // covered (that needs propagation as for the enum sets).
            if (aiml::clearance::flowCheckEnabled()) {
                std::map<std::string, aiml::clearance::FlowNode> flowGraph;
                for (const auto& kv : ctx.functions) {
                    // Own bodies only: a declaration carries no level here.
                    if (kv.second.func == nullptr || kv.second.func->isDeclaration()) { continue; }   // spec/65
                    aiml::clearance::FlowNode n;
                    n.level  = kv.second.clearance_level;
                    n.grants = kv.second.clearance_grants;
                    n.calls  = kv.second.referencedFuncs;
                    flowGraph.emplace(kv.first, std::move(n));
                }
                static_cast<void>(aiml::clearance::checkFlow(flowGraph));
                // spec/65 F65-34: write-down in the body — the same lever, because both are the same
                // wish ("check the privileges statically"), not two decisions.
                static_cast<void>(aiml::clearance::checkWritedown(programAST.get()));
            }

            // Tier-3 dead-prefab (spec/44_8): fold THIS module's prefab decls
            // and instantiation sites into the merged sets.  Sub-compilers have
            // already merged their (transitive) sets up via resolveImport, so at
            // the top level these unions are whole-build complete.
            for (const auto& kv : ctx.prefabDecls) {
                auto itLoc = ctx.prefabDeclLoc.find(kv.first);
                allPrefabDecls.emplace(kv.first,
                    itLoc != ctx.prefabDeclLoc.end() && !itLoc->second.empty()
                        ? itLoc->second : (filename + ": "));
            }
            // Tier 4 (spec/44_8): merge in declarations and method calls.
            for (const auto& kv : ctx.prefabMeta) { allPrefabMeta.emplace(kv.first, kv.second); }
            for (const auto& kv : ctx.prefabInstMethods) {
                allPrefabInstMethods[kv.first].insert(kv.second.begin(), kv.second.end());
            }
            allPrefabDynamicChild.insert(ctx.prefabDynamicChild.begin(),
                                         ctx.prefabDynamicChild.end());
            for (const auto& kv : ctx.prefabVisibleManaged) {
                allPrefabVisibleManaged[kv.first].insert(kv.second.begin(), kv.second.end());
            }
            allPrefabUses.insert(ctx.prefabUses.begin(), ctx.prefabUses.end());
            for (const auto& kv : ctx.serviceDecls) { allServiceDecls.emplace(kv.first, kv.second); }
            allServiceUses.insert(ctx.serviceUses.begin(), ctx.serviceUses.end());

            // Unused-enumerator (spec/49): fold THIS module's declared/used enum
            // members + decl locations into the whole-build sets, per enum.
            for (const auto& kv : ctx.enumDeclMembers) {
                allEnumDeclMembers[kv.first].insert(kv.second.begin(), kv.second.end());
            }
            for (const auto& kv : ctx.enumUsedMembers) {
                allEnumUsedMembers[kv.first].insert(kv.second.begin(), kv.second.end());
            }
            for (const auto& kv : ctx.enumDeclLoc) {
                allEnumDeclLoc.emplace(kv.first, kv.second);
            }   // first decl wins

            // --prefab-report: fold THIS module's wiring facts in, then (at the
            // top-level entry) print the whole-build report and skip warnings —
            // the report supersedes the dead-prefab hint.
            if (reportPrefabsMode) {
                allPrefabReport.insert(allPrefabReport.end(),
                    ctx.prefabReportLines.begin(), ctx.prefabReportLines.end());
                if (!libraryMode) {
                    printPrefabReport(allPrefabReport, filename, prefabReportFilter);
                }
            }

            // Warn once, at the top-level entry, on prefabs that are declared
            // somewhere in the build but never instantiated.  Gate on a complete
            // use-set: a real object/exe build (noCache) compiles every import
            // fresh (no cache-hit skips), and a lone single file has no imports —
            // both give a complete picture.  A warm-cache multi-file JIT run can
            // skip imports, so we stay silent there to avoid false "dead" noise.
            if (!libraryMode && !reportPrefabsMode && (noCache || importedSourceFiles.empty())) {
                // spec/66 §5.6 — a service that nothing in the build touches is dead
                // code: the endpoints would never be reachable.  An ERROR, not a warning.
                for (const auto& sv : allServiceDecls) {
                    if (allServiceUses.count(sv.first) == 0)
                        LOG_ERROR(sv.second + "service '" + sv.first + "' is declared but "
                            "nothing in this build uses it — no endpoint call, no '" + sv.first +
                            "__describe', no instance. Serve it or remove the declaration "
                            "(spec/66 §5.6).");
                }

                for (const auto& kvPrefab : allPrefabDecls) {
                    const std::string& pname = kvPrefab.first;
                    if (allPrefabUses.count(pname) == 0) {
                        LOG_WARNING(kvPrefab.second + "prefab '" + pname + "' is declared but never "
                            "instantiated in this build — no engine.instantiate(\"" +
                            pname + "\") anywhere. Remove the dead `- prefab:` "
                            "declaration or wire it up (spec/44_6).");
                    }
                }

                // ── Tier 4: input reachability (spec/44_8 F44_8-1..6) ──
                // Whole-program like tier 3: a prefab is declared in one file
                // and operated in another.
                {
                    static const std::set<std::string> kInteractive = {
                        "button", "checkbox", "radio", "slider", "dropdown",
                        "text_input", "textbox", "cascade"
                    };
                    // Does anyone ask this instance for pointer input?
                    static const std::set<std::string> kPointerAsk = {
                        "is_hovered", "was_clicked", "child_contains",
                        "child_rect_x", "child_rect_y", "child_rect_w", "child_rect_h",
                        "set_draggable", "set_input_blocking", "get_input_blocking",
                        "set_input_transparent", "get_input_transparent"
                    };
                    // Does anyone read the state of a widget?
                    static const std::set<std::string> kWidgetRead = {
                        "child_clicked", "is_checked", "text_value", "child_focused",
                        "dropdown_value", "dropdown_index", "dropdown_enum",
                        "get_slider_value", "selection", "container_row_count"
                    };
                    // For which types does the box count at all?  A `label`
                    // is drawn by TEXT METRICS (pos + font_size) and takes
                    // no input -- `width: 0` is the normal case there, as the
                    // corpus shows (test_prefab.aiml: 'zone_label' 0x0).  For
                    // everything else the box is the drawing AND the hit area
                    // (child_screen_bbox takes ch.width/ch.height directly).
                    static const std::set<std::string> kBoxed = {
                        "rect", "sprite", "button", "checkbox", "radio", "slider",
                        "dropdown", "text_input", "textbox", "container", "bar"
                    };
                    // `cascade` is deliberately missing here: the runtime builds the
                    // cascade UI (root dropdown + payload rows) itself, and
                    // that its area comes from the declared box is not
                    // established -- the only probe in the corpus declares it without
                    // a size and is in a file that calls itself a
                    // DESIGN DRAFT.  It is interactive nonetheless
                    // (F44_8-1/-4 still apply); only the box rules stay silent
                    // as long as the evidence is missing.
                    auto fmtSize = [](float value) {
                        std::string s = std::to_string(value);
                        while (s.size() > 1 && s.back() == '0') { s.pop_back(); }
                        if (!s.empty() && s.back() == '.') { s.pop_back(); }
                        return s;
                    };
                    const char* const hintEnv = std::getenv("AIML_LINT_PREFAB_INPUT");
                    const bool prefabInputHints = hintEnv != nullptr && std::string(hintEnv) != "0";
                    for (const auto& kvMeta : allPrefabMeta) {
                        const std::string& pname = kvMeta.first;
                        const aiml::prefab::Meta& meta = kvMeta.second;
                        // Never instantiated?  Tier 3 already reports that -- do not
                        // pile anything on here.
                        if (allPrefabUses.count(pname) == 0) { continue; }
                        auto methodsIt = allPrefabInstMethods.find(pname);
                        auto hasMethod = [&](const std::string& m) {
                            return methodsIt != allPrefabInstMethods.end() &&
                                   methodsIt->second.count(m) != 0;
                        };
                        bool anyInteractive = false;
                        for (const auto& ch : meta.children) {
                            if (kInteractive.count(ch.type) != 0) { anyInteractive = true; break; }
                        }

                        // F44_8-1 — click-through prefab with an interactive child
                        if (meta.inputTransparent && !hasMethod("set_input_transparent")) {
                            for (const auto& ch : meta.children) {
                                if (kInteractive.count(ch.type) == 0) { continue; }
                                LOG_ERROR(ch.loc + "prefab '" + pname + "': child '" + ch.name +
                                    "' is a " + ch.type + ", but the prefab is declared "
                                    "`input_transparent: true` — hit_test AND the widget pass "
                                    "both skip such an instance, so this widget can be neither "
                                    "hovered nor clicked. Move the decoration into its own "
                                    "prefab, or switch the value per instance with "
                                    "set_input_transparent (spec/44_8 F44_8-1).");
                            }
                        }

                        for (const auto& ch : meta.children) {
                            if (kBoxed.count(ch.type) == 0) { continue; }   // label/text: box does not count
                            // F44_8-3 — child without an area
                            if (ch.width <= 0.0F || ch.height <= 0.0F) {
                                LOG_ERROR(ch.loc + "prefab '" + pname + "': child '" + ch.name +
                                    "' has size " + fmtSize(ch.width) + "x" + fmtSize(ch.height) +
                                    " — a child without area is drawn nowhere and hit nowhere "
                                    "(spec/44_8 F44_8-3).");
                                continue;
                            }
                            // F44_8-2 — child outside the instance's hit area
                            if (!meta.inputTransparent && meta.width > 0.0F && meta.height > 0.0F &&
                                (ch.pos_x < 0.0F || ch.pos_y < 0.0F ||
                                 ch.pos_x + ch.width  > meta.width ||
                                 ch.pos_y + ch.height > meta.height)) {
                                LOG_WARNING(ch.loc + "prefab '" + pname + "': child '" + ch.name +
                                    "' reaches outside the prefab box (" +
                                    fmtSize(ch.pos_x) + "," + fmtSize(ch.pos_y) + " + " +
                                    fmtSize(ch.width) + "x" + fmtSize(ch.height) + " vs " +
                                    fmtSize(meta.width) + "x" + fmtSize(meta.height) +
                                    ") — hit_test uses the declared prefab size, so the instance "
                                    "is never hovered there while the widget pass still hits the "
                                    "child. Grow the prefab, move the child, or declare the "
                                    "prefab `input_transparent: true` if the overhang is pure "
                                    "decoration (spec/44_8 F44_8-2).");
                            }
                        }

                        // F44_8-4 — two interactive children overlap.
                        // Stacked alternatives are legitimate and are controlled in
                        // real code with set_child_visible, not with
                        // `visible: false` -- if the visibility of one of the
                        // two is managed, the stack is intentional.
                        const std::set<std::string>* managed = nullptr;
                        {
                            auto mv = allPrefabVisibleManaged.find(pname);
                            if (mv != allPrefabVisibleManaged.end()) { managed = &mv->second; }
                        }
                        auto visManaged = [&](const std::string& childName) {
                            return managed != nullptr && managed->count(childName) != 0;
                        };
                        for (size_t ia = 0; ia < meta.children.size(); ++ia) {
                            const auto& cha = meta.children[ia];
                            if (kInteractive.count(cha.type) == 0 || !cha.visible) { continue; }
                            if (cha.width <= 0.0F || cha.height <= 0.0F) { continue; }
                            for (size_t ib = ia + 1; ib < meta.children.size(); ++ib) {
                                const auto& chb = meta.children[ib];
                                if (kInteractive.count(chb.type) == 0 || !chb.visible) { continue; }
                                if (chb.width <= 0.0F || chb.height <= 0.0F) { continue; }
                                const bool apart =
                                    cha.pos_x + cha.width  <= chb.pos_x ||
                                    chb.pos_x + chb.width  <= cha.pos_x ||
                                    cha.pos_y + cha.height <= chb.pos_y ||
                                    chb.pos_y + chb.height <= cha.pos_y;
                                if (apart) { continue; }
                                if (visManaged(cha.name) || visManaged(chb.name)) { continue; }
                                // A WARNING, not an error: whether a stack is intentional
                                // depends on set_child_visible on an
                                // instance -- and the binding var=instantiate
                                // does not see container rows.  In 9rooms, after
                                // the escape hatch, 3 of 6 findings were still
                                // controlled stacks (AckDot).  An error with
                                // this rate would be useless.
                                LOG_WARNING(chb.loc + "prefab '" + pname + "': children '" +
                                    cha.name + "' (" + cha.type + ") and '" + chb.name + "' (" +
                                    chb.type + ") overlap — the widget pass does not stop at the "
                                    "first hit, so ONE click acts on BOTH. Separate the "
                                    "rectangles, or declare one `visible: false` if they are "
                                    "alternatives (spec/44_8 F44_8-4).");
                            }
                        }

                        // F44_8-5 and F44_8-6 are behind AIML_LINT_PREFAB_INPUT=1.
                        // Both rest on the tier-2 binding (var = instantiate
                        // "literal"), and real code passes instances on through helpers
                        // and containers: in 9rooms F44_8-6 reported twenty
                        // prefabs whose widgets are very much read --
                        // through instances the binding does not see.  As a
                        // hint the rule is useful, as a permanent warning it lies.
                        if (!prefabInputHints) { continue; }

                        // F44_8-5 — decoration that can only take hover
                        if (!anyInteractive && !meta.inputTransparent && !meta.draggable) {
                            bool asked = false;
                            for (const auto& m : kPointerAsk) {
                                if (hasMethod(m)) { asked = true; break; }
                            }
                            if (!asked) {
                                LOG_WARNING(meta.loc + "prefab '" + pname + "' has no interactive "
                                    "child and is not `input_transparent` — hit_test returns the "
                                    "topmost VISIBLE instance, so this one takes the hover away "
                                    "from whatever it covers and uses it for nothing. Declare "
                                    "`input_transparent: true` for decoration, or call "
                                    "set_input_blocking(1) on it if it is meant to block "
                                    "(spec/44_8 F44_8-5).");
                            }
                        }

                        // F44_8-6 — declared widget that nobody reads
                        if (anyInteractive && allPrefabDynamicChild.count(pname) == 0) {
                            bool read = false;
                            for (const auto& m : kWidgetRead) {
                                if (hasMethod(m)) { read = true; break; }
                            }
                            if (!read) {
                                std::string names;
                                for (const auto& ch : meta.children) {
                                    if (kInteractive.count(ch.type) == 0) { continue; }
                                    if (!names.empty()) { names += ", "; }
                                    names += "'" + ch.name + "'";
                                }
                                LOG_WARNING(meta.loc + "prefab '" + pname + "': the widget(s) " +
                                    names + " are never read — no child_clicked, is_checked, "
                                    "text_value, dropdown_*, get_slider_value or selection on any "
                                    "instance. The prefab renders and reacts visually, and nothing "
                                    "acts on it (spec/44_8 F44_8-6).");
                            }
                        }
                    }
                }

                // Unused-enumerator (spec/49): warn once, at the top-level entry,
                // on enum members declared somewhere in the build but never
                // referenced as `Enum.Member`.  Same complete-use-set gate as
                // dead-prefab.  V1 counts only explicit symbolic references (not
                // raw ints, persistence, or `enum:`-typed UI bindings), so the
                // decl-location prefix points at the enum block.
                for (const auto& kv : allEnumDeclMembers) {
                    const std::string& enumName = kv.first;
                    auto usedIt = allEnumUsedMembers.find(enumName);
                    for (const auto& member : kv.second) {
                        if (usedIt != allEnumUsedMembers.end() && usedIt->second.count(member) != 0) {
                            continue;
                        }
                        auto locIt = allEnumDeclLoc.find(enumName);
                        std::string loc = (locIt != allEnumDeclLoc.end()) ? locIt->second : "";
                        LOG_WARNING(loc + "enum member '" + enumName + "." + member +
                            "' is never referenced in this build — remove the unused "
                            "enumerator or wire it up.");
                    }
                }
            }
        } else {
            LOG_ERROR(filename + ": AST Builder failed to produce a valid program.");
        }
    } catch (const YAML::Exception& e) {
        // spec/09_1: `"... ${ { call: [<.f, \"x\"] } } ..."` is not valid YAML — the inner quote
        // ENDS the surrounding scalar, and yaml-cpp then reports a structural error ("end of map
        // not found") whose mark can sit many lines away from the cause.  Name the lines that
        // carry the pattern so the author does not have to bisect the file.  A quote is only
        // suspicious INSIDE the interpolation block: between the nested `{` and the last `}` of
        // the line (a closing quote after that belongs to the scalar and is fine).
        std::string hint;
        try {
            std::ifstream hin(filename);
            std::string line;
            std::string hits;
            int32_t ln = 0;
            while (std::getline(hin, line)) {
                ++ln;
                const size_t at = line.find("${");
                bool hit = at != std::string::npos;
                size_t brace = std::string::npos;
                if (hit) { brace = line.find('{', at + 2); hit = brace != std::string::npos; }
                if (hit) { hit = line.find_first_not_of(' ', at + 2) == brace; }   // `${ {`, not `${x}`
                size_t end = std::string::npos;
                if (hit) { end = line.rfind('}'); hit = end != std::string::npos && end > brace; }
                if (hit) { hit = line.find('"', brace) < end; }                    // a quote inside the block
                if (hit) {
                    if (!hits.empty()) { hits += ", "; }
                    hits += std::to_string(ln);
                }
            }
            if (!hits.empty()) {
                hint = " — line(s) " + hits + " interpolate a nested call with a quoted argument"
                       " (`${ { call: [..., \"x\"] } }`): the inner quote ends the scalar, so YAML"
                       " reports a structural error elsewhere. Evaluate the call into its own"
                       " variable first (spec/09_1).";
            }
        } catch (...) {}
        LOG_ERROR(filename + ": YAML Parsing Error during AST Build: " + std::string(e.what())
                  + hint + bareOpKeyHint(filename, e));
    }
    
    // Propagate linked objects from pass 1
    this->linkedObjects = ctx.objectFilesToLink;
    
    // 5. (Legacy __aiml_init terminator removed)
    // 6. Output IR (Module Checkpoint)
    // Note: We do NOT generate 'main' here anymore. 
    // 'main' should be generated only if this is the entry point file.
    
    std::error_code EC;
    llvm::raw_fd_ostream dest(outputFilename, EC, llvm::sys::fs::OF_None);
    if (EC) {
        LOG_ERROR(filename + ": Could not open file: " + EC.message());
        return;
    }
    const float64_t phaseEmitStart = phaseNowMs();
    module_->print(dest, nullptr);
    phaseEmitMs += phaseNowMs() - phaseEmitStart;
    // Save State for JIT/Linker
    linkedObjects = ctx.objectFilesToLink;
    entryPointName = ctx.config.entryPointName;

    LOG_DEBUG("Compiled to " + outputFilename);
}

// ── compileFromString ─────────────────────────────────────────────────────────
// Like compile() but parses from an in-memory YAML string instead of a file.
// No IR file is written; the compiled module stays in module_ for jitRun().
void AIMLCompiler::compileFromString(const std::string& yaml_source_in) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    LOG_DEBUG("compileFromString: " + std::to_string(yaml_source_in.size()) + " bytes");

    // spec/62 §13.5f: a declared pipeline is rewritten into the composed form
    // BEFORE compilation — from a string just as
    // from a file.  Without this a bundle (`sys.code_from`, a
    // `ctx` run) did not know the key `pipeline:`, and a submitted
    // pipeline could only be compiled via a file (spec/62 §20.1).
    std::string yaml_expanded;
    const std::string* use_source = &yaml_source_in;
    std::string yaml_consts;   // spec/72: `when:` and defines, as for a file
    {
        bool constChanged = false;
        if (!aiml::applyBuildConstants(yaml_source_in, "<memory>", yaml_consts, constChanged)) { return; }
        if (constChanged) { use_source = &yaml_consts; }
    }
    if (aiml::sourceHasPipelineDecl(*use_source)) {
        if (aiml::expandPipelineDeclarations(*use_source, "<memory>", yaml_expanded)) {
            use_source = &yaml_expanded;
        }
        else {
            return;
        }   // the rewrite has already said what was wrong
    }
    std::string yaml_with_models;
    if (aiml::injectBuiltinModels(*use_source, yaml_with_models)) {   // spec/62 F62-27
        use_source = &yaml_with_models;
    }
    const std::string& yaml_source = *use_source;

    delete static_cast<CompilerContext*>(compiler_ctx_);
    compiler_ctx_ = nullptr;
    delete static_cast<llvm::IRBuilder<>*>(builder_inst_);
    builder_inst_ = nullptr;

    builder_inst_ = new llvm::IRBuilder<>(*context_);
    auto& builder  = *static_cast<llvm::IRBuilder<>*>(builder_inst_);

    compiler_ctx_ = new CompilerContext(*context_, *module_, builder);
    CompilerContext& ctx = *static_cast<CompilerContext*>(compiler_ctx_);

    ctx.compilerPath = compilerPath;
    ctx.obfuscateLevel = obfuscateLevel; ctx.obfuscateSeed = obfuscateSeed; ctx.obfuscateDensity = obfuscateDensity;
    ctx.ir_gen = AIML::createLLVMGenerator(ctx);
    ctx.currentSourceFile = "<memory>";
    // The caller's wish applies to THIS fresh context (§15).
    ctx.headerOnlyMode = headerOnlyNext_;
    // Builtins before the header scan of imports (same order as compile()):
    // an imported class that implements a builtin interface needs it known.
    registerBuiltins(ctx);
    auto memSeen = std::make_shared<std::unordered_set<std::string>>();
    auto deferredImports = installImportResolver(ctx, memSeen, /*memorySource=*/true);

    static_cast<void>(module_->getOrInsertGlobal("__argc", builder.getInt32Ty()));
    static_cast<void>(module_->getOrInsertGlobal("__argv", builder.getInt8Ty()->getPointerTo()->getPointerTo()));

    try {
        YAML::Node rawSeq = YAML::Load(yaml_source);

        AIML::AST::Builder astBuilder;
        astBuilder.sourceFile = "<memory>";    // location for parser messages
        // Feed each node to the AST builder via a synthesised YAML stream
        std::istringstream ss(yaml_source);
        YAML::Parser parser(ss);
        static_cast<void>(parser.HandleNextDocument(astBuilder));

        auto programAST = astBuilder.takeProgram();
        aiml::foldConstantIfs(programAST.get());   // spec/72 F72-10
        if (programAST) {
            // Assign sourceNodes (zip raw sequence with AST declarations)
            if (rawSeq.IsSequence()) {
                const size_t n = std::min(rawSeq.size(), programAST->declarations.size());
                for (size_t i = 0; i < n; ++i) {
                    programAST->declarations[i]->sourceNode = rawSeq[i];
                }
            }

            // spec/62 F62-27: the built-in ExeOptions is appended to the text (so its
            // lines do not shift the user's) but registered first, before any
            // signature names it.
            for (size_t hi = 0; hi < programAST->declarations.size(); ++hi) {
                auto* const md = dynamic_cast<AIML::AST::ModelDecl*>(programAST->declarations[hi].get());
                if (md != nullptr && md->name == "ExeOptions" && hi > 0) {
                    auto node = std::move(programAST->declarations[hi]);
                    programAST->declarations.erase(programAST->declarations.begin() + hi);
                    programAST->declarations.insert(programAST->declarations.begin(), std::move(node));
                    break;
                }
            }

            AIML::AST::Compiler astCompiler(ctx);
            astCompiler.synthesizeRpcMethods(programAST.get());
            astCompiler.synthesizeServices(programAST.get());        // spec/66 §3
            astCompiler.registerTypes(programAST.get());
            astCompiler.synthesizeServiceBodies(programAST.get());   // spec/66 §4.3
            // Imports to .o, now that all their types are known (as compile() Pass 1.5).
            for (const auto& importPath : *deferredImports) { this->resolveImport(importPath); }
            for (const auto& obj : this->linkedObjects) {
                if (std::find(ctx.objectFilesToLink.begin(), ctx.objectFilesToLink.end(), obj)
                    == ctx.objectFilesToLink.end()) {
                    ctx.objectFilesToLink.push_back(obj);
                }
            }
            astCompiler.compile(programAST.get());
            // spec/65 F65-9 (opt-in, F65-17): privilege flow across the call edges.
            // Runs per compiled file; edges ACROSS files are not yet
            // covered (that needs propagation as for the enum sets).
            if (aiml::clearance::flowCheckEnabled()) {
                std::map<std::string, aiml::clearance::FlowNode> flowGraph;
                for (const auto& kv : ctx.functions) {
                    // Own bodies only: a declaration carries no level here.
                    if (kv.second.func == nullptr || kv.second.func->isDeclaration()) { continue; }   // spec/65
                    aiml::clearance::FlowNode n;
                    n.level  = kv.second.clearance_level;
                    n.grants = kv.second.clearance_grants;
                    n.calls  = kv.second.referencedFuncs;
                    flowGraph.emplace(kv.first, std::move(n));
                }
                static_cast<void>(aiml::clearance::checkFlow(flowGraph));
                // spec/65 F65-34: write-down in the body — the same lever, because both are the same
                // wish ("check the privileges statically"), not two decisions.
                static_cast<void>(aiml::clearance::checkWritedown(programAST.get()));
            }
        } else {
            LOG_ERROR("<memory>: compileFromString: AST builder produced no program");
        }
    } catch (const YAML::Exception& e) {
        LOG_ERROR("<memory>: compileFromString: YAML parse error: " + std::string(e.what()));
    }

    linkedObjects = ctx.objectFilesToLink;
    entryPointName = ctx.config.entryPointName;
}

int32_t AIMLCompiler::compileAndRun(const std::string& yaml_source) {
    // Remember the error count BEFORE compiling: the caller (e.g. an agent that
    // has already executed bundles) may already have counted errors; we are
    // only interested in the ones from THIS run.
    const int32_t errsBefore = Logger::instance().threadErrorCount();
    compileFromString(yaml_source);
    generateEntryPoint();
    // spec/29_2 §17: without this check a bundle with
    // compile errors (e.g. "Unknown function") still reported rc=0 — the
    // receiver would have reported a step as successful that never ran.
    int32_t ret_val{};
    if (Logger::instance().threadErrorCount() > errsBefore) {
        LOG_ERROR("compileAndRun: bundle has compile errors — not executed");
        ret_val = -3;
    } else {
        ret_val = jitRun();
    }
    return ret_val;
}

// ── compileLibraryAndRegister (spec/29_2 §15) ────────────────────────────────
// Compile a library ONCE and make its functions known process-wide.
// Later bundles then only need the DECLARATIONS (see
// compileDeclarationsOnly) — their calls become external symbols that
// MCJIT resolves via DynamicLibrary.  That is the difference between
// "compile the library along with every step" and "compile once, call often".
int32_t AIMLCompiler::compileLibraryAndRegister(const std::string& yaml_source) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    compileFromString(yaml_source);

    loadHostSymbols();
    std::string errStr;
    module_->setTargetTriple(aiml_llvm::triple(llvm::sys::getDefaultTargetTriple()));

    llvm::EngineBuilder eb(std::move(module_));
    static_cast<void>(eb.setErrorStr(&errStr));
    static_cast<void>(eb.setEngineKind(llvm::EngineKind::JIT));
    llvm::ExecutionEngine* eng = eb.create();
    int32_t ret_val{};
    if (eng == nullptr) {
        LOG_ERROR("compileLibraryAndRegister: engine creation failed: " + errStr);
        ret_val = -1;
    } else {
        addImportObjects(eng);
        eng->finalizeObject();

        CompilerContext* const c = static_cast<CompilerContext*>(compiler_ctx_);
        int32_t registered = 0;
        std::string missed;
        if (c != nullptr) {
            for (const auto& kv : c->functions) {
                if (kv.first.empty()) { continue; }
                const uint64_t addr = eng->getFunctionAddress(kv.first);
                if (addr == 0) { missed += " " + kv.first; continue; }
                llvm::sys::DynamicLibrary::AddSymbol(kv.first, reinterpret_cast<void*>(static_cast<intptr_t>(addr)));
                ++registered;
            }
        }
        if (!missed.empty())
            LOG_WARNING("compileLibraryAndRegister: without address:" + missed);
        // Keep the engine: otherwise the code is freed and the addresses just
        // registered point into nothing.
        engine_ = eng;
        LOG_WARNING("compileLibraryAndRegister: " + std::to_string(registered) + " of " +
                    std::to_string(c != nullptr ? c->functions.size() : 0) + " entries registered");
        ret_val = registered;
    }
    return ret_val;
}

// ── compileDeclarationsOnly (spec/29_2 §15) ──────────────────────────────────
// Take over signatures, do NOT generate bodies.  Cheap, because the expensive
// code generation is dropped; the calls end up as external symbols in the module.
void AIMLCompiler::compileDeclarationsOnly(const std::string& yaml_source) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // The flag belongs to the compiler, not to the context: compileFromString
    // creates the context ANEW, and what one set beforehand in the old one is
    // gone afterwards (found 2026-10-25 while building `ctx`, spec/29_2 §14a).
    const bool prev = headerOnlyNext_;
    headerOnlyNext_ = true;
    compileFromString(yaml_source);
    headerOnlyNext_ = prev;
}

// ── execInContext (spec/29_2 §14a) ──────────────────────────────────────────
//
// One compiler, many bundles.  The difference from `compileAndRun` is only
// one, but it is the point of the whole exercise: the instance stays in place.
//
// Three things must happen per call for this:
//   1. A FRESH module — the previous one passed over via std::move when its
//      engine was built and no longer exists here.
//   2. Repeat the declarations of the earlier bundles in the new module.
//      Their bodies are in the old engines; `DynamicLibrary::AddSymbol`
//      makes them findable, and MCJIT resolves the call through it.  Using an
//      `llvm::Function*` from another module directly would be
//      invalid IR — that is the reason for the detour, not caution.
//   3. Keep the engine.  If it is freed, the addresses just registered
//      point into nothing (the same lesson as with `sys.lib_load`, §15).
// ── addImportObjects ─────────────────────────────────────────────────────────
// The .o of this bundle's imports into its engine — each once per compiler: a
// later bundle of the same context reaches them through the symbols the first
// one published (DynamicLibrary), and a second copy would be a duplicate.
void AIMLCompiler::addImportObjects(llvm::ExecutionEngine* eng) {
    for (const auto& objPath : linkedObjects) {
        if (ctx_loaded_objects_.count(objPath) != 0) { continue; }
        auto bufferOrErr = llvm::MemoryBuffer::getFile(objPath);
        if (std::error_code EC = bufferOrErr.getError()) {
            LOG_ERROR("import object " + objPath + ": " + EC.message());
            continue;
        }
        std::unique_ptr<llvm::MemoryBuffer> buf = std::move(bufferOrErr.get());
        auto objOrErr = llvm::object::ObjectFile::createObjectFile(buf->getMemBufferRef());
        if (!objOrErr) {
            llvm::consumeError(objOrErr.takeError());
            LOG_ERROR("import object " + objPath + ": not an object file");
            continue;
        }
        eng->addObjectFile(std::move(objOrErr.get()));
        ctx_obj_buffers_.push_back(std::move(buf));
        ctx_loaded_objects_.insert(objPath);
    }
    for (const auto& p : importedSourceFiles) { ctx_imported_paths_.insert(p); }
}

void AIMLCompiler::setPackageTable(const std::string& path) { packageTable_ = path; }

int32_t AIMLCompiler::execInContext(const std::string& yaml_source) {
    return compileInContext(yaml_source, /*run_entry=*/true);
}

// spec/29_2 §14b (F29_2-…n): compile AND link in, without calling the
// entry point.  A controller that accepts foreign source text
// wants to check and read it — not run it (cosmos F96-28).
int32_t AIMLCompiler::loadInContext(const std::string& yaml_source) {
    return compileInContext(yaml_source, /*run_entry=*/false);
}

int32_t AIMLCompiler::compileInContext(const std::string& yaml_source, bool run_entry) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // A fresh module, if the previous one has passed to its engine.
    // The CONTEXT is created anew by compileFromString anyway — that is why
    // the earlier bundles are DECLARED again here: their signatures
    // must be in the new module, their bodies are in the old engines.
    if (!module_) {
        module_ = std::make_unique<llvm::Module>("aiml_ctx", *context_);
        module_->setTargetTriple(aiml_llvm::triple(llvm::sys::getDefaultTargetTriple()));
        for (const auto& earlier : ctx_sources_) { compileDeclarationsOnly(earlier); }
    }

    // spec/29_2 §14b (F29_2-…l): record the messages of THIS bundle.
    // `-3` means "did not work" and is worthless to a host that has to tell a
    // human WHAT was wrong.  It is reset on every
    // run, otherwise the third one reports the errors of the first.
    Logger& logger = Logger::instance();
    const bool wasCollecting = logger.isCollecting();
    const size_t diagsBefore = logger.diags().size();
    logger.setCollect(true);
    ctx_errors_.clear();

    const int32_t errsBefore = logger.threadErrorCount();
    compileFromString(yaml_source);
    generateEntryPoint();

    const std::vector<Logger::Diag>& diags = logger.diags();
    for (size_t i = diagsBefore; i < diags.size(); ++i) {
        if (diags[i].sev != nullptr && std::string(diags[i].sev) == "error") {
            ctx_errors_.push_back(diags[i].text);
        }
    }
    logger.setCollect(wasCollecting);

    if (logger.threadErrorCount() > errsBefore) {
        LOG_ERROR("execInContext: bundle has compile errors — not executed");
        return -3;
    }

    llvm::Function* const mainFunc = module_->getFunction("main");
    if (mainFunc == nullptr && run_entry) {
        LOG_ERROR("execInContext: no entry point in the bundle");
        return -1;
    }

    loadHostSymbols();
    module_->setTargetTriple(aiml_llvm::triple(llvm::sys::getDefaultTargetTriple()));

    std::string errStr;
    llvm::EngineBuilder eb(std::move(module_));
    static_cast<void>(eb.setErrorStr(&errStr));
    static_cast<void>(eb.setEngineKind(llvm::EngineKind::JIT));
    llvm::ExecutionEngine* eng = eb.create();
    if (eng == nullptr) {
        LOG_ERROR("execInContext: cannot build engine: " + errStr);
        return -1;
    }
    addImportObjects(eng);
    eng->finalizeObject();
    ctx_engines_.push_back(eng);

    // Make known what this bundle defined — for the next one.
    // The context is the one compileFromString has just created.
    CompilerContext* const c = static_cast<CompilerContext*>(compiler_ctx_);
    if (c == nullptr) { return -2; }
    for (const auto& fn : c->functions) {
        if (fn.first.empty()) { continue; }
        const uint64_t addr = eng->getFunctionAddress(fn.first);
        if (addr != 0) { llvm::sys::DynamicLibrary::AddSymbol(fn.first, reinterpret_cast<void*>(addr)); }
    }

    ctx_sources_.push_back(yaml_source);

    if (!run_entry) {
        // The context stays set, so that a later `cx.call` lands in this
        // engine — nothing has run.
        return 0;
    }

    aiml_set_active_context(compiler_ctx_, eng);
    std::vector<llvm::GenericValue> noArgs;
    compiling.unlock();   // the bundle's own code runs outside the lock
    llvm::GenericValue rv = eng->runFunction(mainFunc, noArgs);
    aiml_set_active_context(nullptr, nullptr);

    return static_cast<int>(rv.IntVal.getSExtValue());
}

// symbolAddress: where is the symbol?  The engines of this context are
// searched, newest first — a later bundle may overwrite an earlier
// one, and whoever asks means the state as of now.
uint64_t AIMLCompiler::symbolAddress(const std::string& name) const {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    uint64_t ret_val{};
    bool ret_found = false;
    for (auto it = ctx_engines_.rbegin(); it != ctx_engines_.rend(); ++it) {
        const uint64_t addr = (*it)->getFunctionAddress(name);
        if (addr != 0) { ret_val = addr; ret_found = true; break; }
    }
    if (!ret_found) {
        ret_val = 0;
    }
    return ret_val;
}

uint64_t AIMLCompiler::compileChunkAndGetAddress(const std::string& yaml_source,
                                                   const std::string& funcName) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // Compile the YAML (may contain class/model/def nodes — full dependency context).
    compileFromString(yaml_source);

    // Create a JIT engine without running any entry point.
    loadHostSymbols();

    std::string errStr;
    module_->setTargetTriple(aiml_llvm::triple(llvm::sys::getDefaultTargetTriple()));

    llvm::EngineBuilder eb(std::move(module_));
    static_cast<void>(eb.setErrorStr(&errStr));
    static_cast<void>(eb.setEngineKind(llvm::EngineKind::JIT));

    llvm::ExecutionEngine* eng = eb.create();
    if (eng == nullptr) {
        LOG_ERROR("compileChunkAndGetAddress: engine creation failed: " + errStr);
        return 0;
    }
    eng->finalizeObject();

    // Try to look up the function by name.
    const uint64_t addr = eng->getFunctionAddress(funcName);
    if (addr != 0) {
        engine_ = eng;
        return addr;
    }

    // No callable function found — check if it's a class/model (sentinel 1 = success).
    CompilerContext* const ctx = static_cast<CompilerContext*>(compiler_ctx_);
    if (ctx != nullptr && ctx->classes.count(funcName) != 0) {
        engine_ = eng;
        return 1;  // sentinel: class/model compiled successfully
    }

    LOG_WARNING("compileChunkAndGetAddress: '" + funcName + "' not found in compiled chunk");
    delete eng;
    return 0;
}

void AIMLCompiler::generateEntryPoint() {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // This method generates the 'int main(int argc, char** argv)' entry point.
    // It should only be called if we are building an executable or running JIT.
    
    LOG_DEBUG("Generating Entry Point...");
    llvm::IRBuilder<> builder(*context_);
    
    // 1. Check for User-Defined 'main' (or custom entry point)
    llvm::Function* userMain = module_->getFunction(entryPointName);
    if (userMain != nullptr) {
        LOG_DEBUG("User defined entry point found. Renaming to __aiml_user_" + entryPointName);
        userMain->setName("__aiml_user_" + entryPointName);
    }

    // 2. Create Standard Main: int main(int argc, char** argv)
    std::vector<llvm::Type*> mainArgs = { builder.getInt32Ty(), builder.getInt8Ty()->getPointerTo()->getPointerTo() };
    llvm::FunctionType* const funcType = llvm::FunctionType::get(builder.getInt32Ty(), mainArgs, false);
    llvm::Function* mainFunc = llvm::Function::Create(funcType, llvm::Function::ExternalLinkage, "main", *module_);
    
    llvm::BasicBlock* const entry = llvm::BasicBlock::Create(*context_, "entry", mainFunc);
    builder.SetInsertPoint(entry);
    
    // 3. Setup Globals: __argc, __argv
    // ExternalLinkage so that other compilation units (e.g. core/cfg_loader.aiml,
    // which call sys.get_arg) can reference the same symbol.
    static_cast<void>(module_->getOrInsertGlobal("__argc", builder.getInt32Ty()));
    llvm::GlobalVariable* argcGlobal = module_->getNamedGlobal("__argc");
    argcGlobal->setLinkage(llvm::GlobalValue::ExternalLinkage);
    argcGlobal->setInitializer(builder.getInt32(0));

    static_cast<void>(module_->getOrInsertGlobal("__argv", builder.getInt8Ty()->getPointerTo()->getPointerTo()));
    llvm::GlobalVariable* argvGlobal = module_->getNamedGlobal("__argv");
    argvGlobal->setLinkage(llvm::GlobalValue::ExternalLinkage);
    argvGlobal->setInitializer(llvm::ConstantPointerNull::get(builder.getInt8Ty()->getPointerTo()->getPointerTo()));

    // Store Arguments
    llvm::Function::arg_iterator args = mainFunc->arg_begin();
    llvm::Value* argcVal = args++;
    argcVal->setName("argc");
    llvm::Value* argvVal = args++;
    argvVal->setName("argv");
    
    static_cast<void>(builder.CreateStore(argcVal, argcGlobal));
    static_cast<void>(builder.CreateStore(argvVal, argvGlobal));

    // 3.5. Disable stdout buffering: setvbuf(stdout, NULL, _IONBF, 0)
    {
        llvm::Type* const i8p = builder.getInt8Ty()->getPointerTo();
        llvm::GlobalVariable* stdoutGV = module_->getGlobalVariable("stdout");
        if (stdoutGV == nullptr) {
            stdoutGV = new llvm::GlobalVariable(
                *module_, i8p, false,
                llvm::GlobalValue::ExternalLinkage,
                nullptr, "stdout");
        }
        llvm::Value* const stdoutVal = builder.CreateLoad(i8p, stdoutGV, "stdout_ptr");
        // size_t width follows the target's pointer width (i64 on x86_64, i32 on wasm32).
        llvm::Type* const sizeTy = builder.getIntNTy(
            module_->getDataLayout().getPointerSizeInBits());
        llvm::FunctionType* const setvbufTy = llvm::FunctionType::get(
            builder.getInt32Ty(),
            {i8p, i8p, builder.getInt32Ty(), sizeTy},
            false);
        llvm::FunctionCallee setvbufFn = module_->getOrInsertFunction("setvbuf", setvbufTy);
        static_cast<void>(builder.CreateCall(setvbufFn, {
            stdoutVal,
            llvm::ConstantPointerNull::get(static_cast<llvm::PointerType*>(i8p)),
            builder.getInt32(2),               // _IONBF
            llvm::ConstantInt::get(sizeTy, 0)  // size (ignored for _IONBF)
        }));
    }

    // 3.9. Initialize AIML_TRACE.
    // If AIML_TRACE was set in the build environment (e.g. via exodus.json env section),
    // bake the value into the binary so the AOT binary traces without needing the env var at runtime.
    // Otherwise fall back to reading the env var at runtime (JIT default).
    {
        const char* const baked_trace = getenv("AIML_TRACE");
        if (baked_trace != nullptr && *baked_trace != 0) {
            // Bake the compile-time AIML_TRACE value as a string literal into the binary.
            llvm::Value* const bakedStr = builder.CreateGlobalString(baked_trace, "__aiml_trace_baked");
            std::vector<llvm::Type*> traceInitBakedArgs = {builder.getPtrTy()};
            llvm::FunctionType* const ft = llvm::FunctionType::get(builder.getVoidTy(), traceInitBakedArgs, false);
            llvm::FunctionCallee traceInitFn = module_->getOrInsertFunction("aiml_trace_init_baked", ft);
            static_cast<void>(builder.CreateCall(traceInitFn, {bakedStr}));
        } else {
            llvm::FunctionType* const ft = llvm::FunctionType::get(builder.getVoidTy(), {}, false);
            llvm::FunctionCallee traceInitFn = module_->getOrInsertFunction("aiml_trace_init", ft);
            static_cast<void>(builder.CreateCall(traceInitFn));
        }
    }

    // 3.91. AIML_MEM_DIFF (spec/48) — compile-time gated via COMPILER-BAKED ACTIVATION (AIML_TRACE
    // model): the leaf-allocation tracker in libaiml is inert (a single never-taken branch) unless
    // this init call is emitted, and it is emitted ONLY when AIML_MEM_DIFF is set in the build env
    // (exodus.json). No runtime getenv, no defines. The output file + dump interval are baked from
    // AIML_MEM_DIFF_FILE / AIML_MEM_DIFF_INTERVAL (compile-time), so the running app needs no env.
    {
        const char* const md = getenv("AIML_MEM_DIFF");
        const bool md_on = md != nullptr && *md != 0 && aiml::rt::str_compare(md, "0") != 0 && aiml::rt::str_compare(md, "off") != 0 && aiml::rt::str_compare(md, "OFF") != 0
                     && aiml::rt::str_compare(md, "false") != 0 && aiml::rt::str_compare(md, "FALSE") != 0;
        if (md_on) {
            // Copied at once: a later getenv may overwrite the string an earlier one returned.
            const char* env = getenv("AIML_MEM_DIFF_FILE");
            const std::string mdFile = (env != nullptr) ? env : "";
            env = getenv("AIML_MEM_DIFF_INTERVAL");
            const bool hasIv = env != nullptr;
            const std::string mdIv = (env != nullptr) ? env : "";
            env = getenv("AIML_MEM_DIFF_ENDPOINT");   // HTTP receiver (memlog host) for WASM
            const std::string mdEnd = (env != nullptr) ? env : "";
            const intptr_t ivVal = hasIv ? atol(mdIv.c_str()) : 60;
            // int32 interval (fixed width): matches the C int32_t param on native AND wasm32 — `long`
            // is 32-bit on wasm32, so an i64 arg would mismatch the callee there (wasm-ld error).
            llvm::Value* const fileArg = mdFile.empty() == 0
                ? static_cast<llvm::Value*>(builder.CreateGlobalString(mdFile, "__aiml_memdiff_file"))
                : llvm::ConstantPointerNull::get(builder.getPtrTy());
            llvm::Value* const endArg = mdEnd.empty() == 0
                ? static_cast<llvm::Value*>(builder.CreateGlobalString(mdEnd, "__aiml_memdiff_endpoint"))
                : llvm::ConstantPointerNull::get(builder.getPtrTy());
            llvm::FunctionType* const ft = llvm::FunctionType::get(
                builder.getVoidTy(), {builder.getPtrTy(), builder.getInt32Ty(), builder.getPtrTy()}, false);
            llvm::FunctionCallee initFn = module_->getOrInsertFunction("aiml_memdiff_init_baked", ft);
            static_cast<void>(builder.CreateCall(initFn, { fileArg, builder.getInt32(static_cast<int32_t>(ivVal)), endArg }));
        }
    }

    // 3.95. Initialize Asset Registry (spec/44_7).  The compile-time
    // AssetScanner state lives only in the compiler process; the wasm/aot
    // binary starts with an empty singleton.  std::filesystem walks of
    // emscripten's preloaded VFS are unreliable, so we emit one explicit
    // register call per known (kind, stem, path) entry.  Path is computed
    // cwd-relative (`assets/items/hammer.png`) which works as a relative
    // path in both native (cwd=project root) and WASM (cwd=/).
    {
        llvm::Type* const i8p  = builder.getInt8Ty()->getPointerTo();
        llvm::Type* const i32t = builder.getInt32Ty();
        llvm::FunctionType* const regFt = llvm::FunctionType::get(
            builder.getVoidTy(), {i32t, i8p, i8p}, false);
        llvm::FunctionCallee regFn = module_->getOrInsertFunction(
            "aiml_asset_runtime_register", regFt);
        llvm::FunctionCallee regVenvFn = module_->getOrInsertFunction(
            "aiml_asset_runtime_register_venv",
            llvm::FunctionType::get(builder.getVoidTy(), {i32t, i8p, i8p, i8p, i8p}, false));
        std::error_code rec;
        std::filesystem::path cwd = std::filesystem::current_path(rec);
        // spec/68 F68-128: the venv's asset files do not move with the working
        // directory — they are registered by their absolute path.
        const std::string venvAssets = aiml::venv::ownAssetRoot();
        auto inVenvAssets = [&](const std::string& p) {
            return !venvAssets.empty() && p.size() > venvAssets.size() &&
                   p.compare(0, venvAssets.size(), venvAssets) == 0 && p[venvAssets.size()] == '/';
        };
        auto kindIdx = [](AIML::AssetKind k) -> int {
            switch (k) {
                case AIML::AssetKind::Texture: return 0;
                case AIML::AssetKind::Audio:   return 1;
                case AIML::AssetKind::Shader:  return 2;
                case AIML::AssetKind::Font:    return 3;
                case AIML::AssetKind::Data:    return 4;
                case AIML::AssetKind::Mesh:    return 5;
                default: return -1;
            }
        };
        const auto& assetStores = AIML::AssetScanner::instance().all_stores();
        for (const auto& [kind, store] : assetStores) {
            const int32_t kidx = kindIdx(kind);
            if (kidx < 0) { continue; }
            for (const auto& [stem, entry] : store) {
                std::error_code rel_ec;
                std::filesystem::path rel = std::filesystem::relative(entry.abs_path, cwd, rel_ec);
                std::string path_str = (rel_ec || inVenvAssets(entry.abs_path)) ? entry.abs_path : rel.string();
                llvm::Value* const stemV = builder.CreateGlobalString(stem, "__a_stem");
                llvm::Value* const pathV = builder.CreateGlobalString(path_str, "__a_path");
                // spec/68 F68-188: a file of the venv's package is looked up in the venv the
                // program runs in, so a venv can move.
                if (inVenvAssets(entry.abs_path)) {
                    const std::string project = std::filesystem::path(venvAssets).filename().string();
                    llvm::Value* const projectV = builder.CreateGlobalString(project, "__a_project");
                    llvm::Value* const relV = builder.CreateGlobalString(entry.abs_path.substr(venvAssets.size() + 1), "__a_rel");
                    static_cast<void>(builder.CreateCall(regVenvFn, {builder.getInt32(kidx), stemV, projectV, relV, pathV}));
                    continue;
                }
                static_cast<void>(builder.CreateCall(regFn, {builder.getInt32(kidx), stemV, pathV}));
            }
        }
    }

    // 4. Call __aiml_init()
    llvm::Function* const initFunc = module_->getFunction("__aiml_init");
    if (initFunc != nullptr) {
        static_cast<void>(builder.CreateCall(initFunc));
    } else {
        LOG_WARNING("__aiml_init not found, skipping initialization.");
    }
    
    // 5. Call User Main (if exists)
    if (userMain != nullptr) {
        // Check signature of user main
        // We support:
        // - void main()
        // - int main()
        // - int main(int argc, char** argv)
        // - void main(int argc, char** argv)
        
        // Actually, LLVM Function Type check is strict.
        llvm::FunctionType* const userType = userMain->getFunctionType();
        const size_t numParams = userType->getNumParams();
        
        std::vector<llvm::Value*> callArgs;
        if (numParams == 2) {
             callArgs.push_back(argcVal);
             callArgs.push_back(argvVal);
        }
        // If 0 params, callArgs empty.
        
        llvm::Value* const result = builder.CreateCall(userMain, callArgs);
        
        // Return Result
        if (result->getType()->isIntegerTy()) {
            static_cast<void>(builder.CreateRet(result));
        } else {
             static_cast<void>(builder.CreateRet(builder.getInt32(0)));
        }
        
    } else {
        // No user main, just return 0 (Script mode finished)
        static_cast<void>(builder.CreateRet(builder.getInt32(0)));
    }
    
    LOG_DEBUG("Entry Point generated.");
}

void AIMLCompiler::setTargetTriple(const std::string& triple) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // Re-register all targets so non-native triples (e.g. wasm32) are available.
    llvm::InitializeAllTargetInfos();
    llvm::InitializeAllTargets();
    llvm::InitializeAllTargetMCs();
    llvm::InitializeAllAsmParsers();
    llvm::InitializeAllAsmPrinters();

    std::string err;
    auto* const target = llvm::TargetRegistry::lookupTarget(aiml_llvm::triple(triple), err);
    if (target == nullptr) {
        LOG_ERROR("setTargetTriple: " + err);
    } else {
        llvm::TargetOptions opt;
        auto rm = std::optional<llvm::Reloc::Model>(llvm::Reloc::PIC_);
        auto* const tm = target->createTargetMachine(aiml_llvm::triple(triple), "generic", "", opt, rm);
        module_->setDataLayout(tm->createDataLayout());
        module_->setTargetTriple(aiml_llvm::triple(triple));
        targetTripleStr = triple;
        LOG_DEBUG("compiler target set to " + triple);
    }
}

// spec/70 §12.  An aiml function keeps its name in the module, so a program's own
// `pow(f64, f64)` looks like the C library's to LLVM, which would then fold
// pow(2.0, 5.0) to 32 whatever the body says.  `nobuiltin` takes that reading away:
// from the functions defined here and from those only declared here (imports).
void AIMLCompiler::optimizeForOutput(llvm::TargetMachine* tm) {
    if (optimizeLevel > 0) {
        const float64_t started = phaseNowMs();
        for (auto& F : *module_) {
            if (!F.isDeclaration() && !F.hasLocalLinkage()) { F.addFnAttr(llvm::Attribute::NoBuiltin); }
        }
        const CompilerContext* const ctx = static_cast<const CompilerContext*>(compiler_ctx_);
        if (ctx != nullptr) {
            for (const auto& kv : ctx->functions) {
                if (kv.second.func != nullptr) { kv.second.func->addFnAttr(llvm::Attribute::NoBuiltin); }
            }
        }
        aiml::optimizeModule(*module_, tm, optimizeLevel);
        phaseEmitMs += phaseNowMs() - started;
    }
}

void AIMLCompiler::setAssetRoots(const std::string& commaList) {
    assetRootsStr = commaList;
}

void AIMLCompiler::saveModule(const std::string& outputFilename) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // The IR is verified BEFORE writing — just as in the JIT path and in
    // compileToObject.  Previously this path went to disk unverified, and
    // that is the path exodus uses for .ll output: a call with the
    // wrong argument count thus ended up in the build without anyone saying anything.
    //
    // Measured 2026-10-14 (cosmos): a method got a parameter, three
    // call sites stayed unchanged — the build was GREEN, and in the
    // generated .ll both forms stood side by side:
    //   call void @AgentsScreen_apply_output(ptr %this_ptr)
    //   call void @AgentsScreen_apply_output(ptr %this_ptr22, ptr %agents_val)
    // The same source as a JIT run was correctly rejected.  A path that
    // checks less than the other is worse than none: it creates
    // trust in a binary that nobody has checked.
    {
        bool anyFail = false;
        for (auto& F : *module_) {
            std::string errMsg;
            llvm::raw_string_ostream errStream(errMsg);
            if (llvm::verifyFunction(F, &errStream)) {
                LOG_ERROR("Function '" + F.getName().str() + "' verification FAILED before saveModule: " + errMsg);
                anyFail = true;
            }
        }
        std::string modErr;
        llvm::raw_string_ostream modStream(modErr);
        if (llvm::verifyModule(*module_, &modStream)) {
            LOG_ERROR("Module verification FAILED before saveModule: " + modErr);
            anyFail = true;
        }
        if (anyFail) {
            // Do NOT write: a faulty .ll would otherwise be processed further
            // or — worse — an old, valid file would be left in place and the
            // build would appear green.
            LOG_ERROR("saveModule: refusing to write invalid IR to " + outputFilename);
            return;
        }
    }
    if (optimizeLevel > 0) {
        const std::unique_ptr<llvm::TargetMachine> tm =
            outputTargetMachine(targetTripleStr.empty() ? llvm::sys::getDefaultTargetTriple() : targetTripleStr,
                                optimizeLevel);
        if (!tm) { return; }
        optimizeForOutput(tm.get());
    }
    std::error_code EC;
    llvm::raw_fd_ostream dest(outputFilename, EC, llvm::sys::fs::OF_None);
    if (EC) {
        LOG_ERROR("saveModule: could not open " + outputFilename + ": " + EC.message());
        return;
    }
    module_->print(dest, nullptr);
    LOG_DEBUG("Saved module IR to " + outputFilename);
}

void AIMLCompiler::compileToObject(const std::string& /*filename*/, const std::string& outputFilename) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // §11.2: total runs from the first parse to the last write.  The object
    // output happens AFTER compile(), so it keeps counting here -- otherwise
    // the object path reports a total that is smaller than its emit phase
    // (measured: total=33, emit=55).
    struct TotalGuard {
        TotalGuard() = default;
        TotalGuard(const TotalGuard&) = delete;
        TotalGuard& operator=(const TotalGuard&) = delete;
        TotalGuard(TotalGuard&&) = delete;
        TotalGuard& operator=(TotalGuard&&) = delete;
        float64_t started; float64_t& acc;
        ~TotalGuard() { acc += phaseNowMs() - started; }
    } totalGuard{phaseNowMs(), phaseTotalMs};
    // Reuse compile logic to generate IR in module_
    // TODO: Refactor compile() to separate IR generation from file output to avoid double work or side effects
    
    // IMPLEMENTATION:
    // 1. Initialize targets
    llvm::InitializeAllTargetInfos();
    llvm::InitializeAllTargets();
    llvm::InitializeAllTargetMCs();
    llvm::InitializeAllAsmParsers();
    llvm::InitializeAllAsmPrinters();

    auto targetTriple = llvm::sys::getDefaultTargetTriple();
    module_->setTargetTriple(aiml_llvm::triple(targetTriple));

    std::string error;
    const auto target = llvm::TargetRegistry::lookupTarget(aiml_llvm::triple(targetTriple), error);

    if (target == nullptr) {
        LOG_ERROR("Target not found: " + error);
        return;
    }

    const auto cpu = "generic";
    const auto features = "";

    llvm::TargetOptions opt;
    // Set Relocation Model to PIC (Position Independent Code)
    auto rm = std::optional<llvm::Reloc::Model>(llvm::Reloc::PIC_);
    auto targetMachine = target->createTargetMachine(aiml_llvm::triple(targetTriple), cpu, features, opt, rm,
                                                     std::nullopt, aiml::codeGenLevel(optimizeLevel));

    module_->setDataLayout(targetMachine->createDataLayout());

    std::error_code EC;
    llvm::raw_fd_ostream dest(outputFilename, EC, llvm::sys::fs::OF_None);

    if (EC) {
        LOG_ERROR("Could not open file: " + EC.message());
        return;
    }

    llvm::legacy::PassManager pass;
    const auto fileType = llvm::CodeGenFileType::ObjectFile;

    if (targetMachine->addPassesToEmitFile(pass, dest, nullptr, fileType)) {
        LOG_ERROR("TargetMachine can't emit a file of this type");
        return;
    }

    // Verify module before running passes to catch null-type GEPs early.
    {
        bool anyFail = false;
        // Per-function verification to identify the failing function.
        for (auto& F : *module_) {
            std::string errMsg;
            llvm::raw_string_ostream errStream(errMsg);
            if (llvm::verifyFunction(F, &errStream)) {
                LOG_ERROR("Function '" + F.getName().str() + "' verification FAILED: " + errMsg);
                anyFail = true;
            }
        }
        std::string errMsg;
        llvm::raw_string_ostream errStream(errMsg);
        if (llvm::verifyModule(*module_, &errStream)) {
            LOG_ERROR("Module verification FAILED before compileToObject: " + errMsg);
            anyFail = true;
        }
        if (anyFail) {
            // Dump IR to a temp file for inspection.
            std::error_code ec;
            llvm::raw_fd_ostream irDump("/tmp/aiml_bad_module.ll", ec, llvm::sys::fs::OF_None);
            if (!ec) { module_->print(irDump, nullptr); }
            LOG_ERROR("IR dumped to /tmp/aiml_bad_module.ll");
            return; // Do not run passes on invalid IR — they would crash or corrupt output.
        }
    }

    optimizeForOutput(targetMachine);
    const float64_t phaseObjStart = phaseNowMs();
    static_cast<void>(pass.run(*module_));
    phaseEmitMs += phaseNowMs() - phaseObjStart;
    LOG_INFO("Object code written to " + outputFilename);
}

// ── Uncaught-exception message capture ───────────────────────────────────────
// AIML `throw` records its exception's `message` right before __cxa_throw, so
// the top-level try/catch in jitRun can report it when nothing catches the
// exception (spec/22: unhandled → print message to stderr + sys.exit(2)).
// Without this the exception would unwind out of runFunction() and std::terminate
// the process (core dump, no diagnostic). The storage lives in the runtime
// (src/sys/log_runtime.cpp), so that AOT and wasm32 targets link it in.

int32_t AIMLCompiler::jitRun() {
    // No program arguments: argv[0] only.
    static char* dummyArgv[] = { const_cast<char*>("aiml_jit"), nullptr };
    return jitRun(1, dummyArgv);
}

// JIT execution. Both entry points share this path so a program started with
// arguments (`aiml prog.aiml -- a b`) gets the same environment as one without:
// host symbols, exodus.json libraries, runtime symbols and — crucially — the
// object files of imported modules. The argv overload used to skip all of that
// and call main directly, so any imported function was an unresolved (null)
// address and multi-file programs crashed as soon as they received arguments.
// argc/argv must remain valid for the entire duration of execution.
int32_t AIMLCompiler::jitRun(int32_t argc, char** argv) {
    aiml::CompileLock compiling(aiml::compileMutex());   // spec/62 F62-99
    // EXTREMELY IMPORTANT: Load host process symbols so JIT can find malloc, printf, etc.
    LOG_DEBUG("LoadLibraryPermanently...");
    const bool loadFailed = llvm::sys::DynamicLibrary::LoadLibraryPermanently(nullptr);
    if (loadFailed) {
        LOG_ERROR("LoadLibraryPermanently failed!");
        return 1;
    }

    // Pre-load user libraries declared in exodus.json linker.libraries so that
    // extern "C" symbols are resolvable in JIT mode (AOT lets the linker handle it).
    {
        std::string exodusPath = "exodus.json";
        std::ifstream ef(exodusPath);
        if (ef.good()) {
            try {
                const YAML::Node ecfg = YAML::LoadFile(exodusPath);

                // Collect library_paths for fallback search
                std::vector<std::string> libPaths;
                if (ecfg["linker"] && ecfg["linker"]["library_paths"]) {
                    // __exodus_cache means the cache aiml uses (spec/68 F68-2): the venv's,
                    // else $EXODUS_CACHE, else ./__exodus_cache.
                    const std::string exoCache = aiml::venv::exodusCacheDir();
                    const YAML::Node libPathNodes = ecfg["linker"]["library_paths"];
                    for (const auto& lp : libPathNodes) {
                        std::string p = lp.as<std::string>();
                        if (p.rfind("__exodus_cache", 0) == 0) {
                            p = exoCache + p.substr(std::string("__exodus_cache").size());
                        }
                        libPaths.push_back(p);
                    }
                }

                // Helper: load soName from the project's library_paths first (exact
                // name, then soName.N), and only then by bare name from the system
                // search path.  Bare name first loaded a SECOND copy of a library the
                // compiler already has from its pinned cache whenever the host also
                // has one (libLLVM-18.so from /usr/lib next to the cached
                // libLLVM.so.18.1): two LLVMs register their command-line options
                // twice and abort ("Option ... registered more than once").
                auto tryLoad = [&](const std::string& soName) {
                    std::string err;
                    for (const auto& dir : libPaths) {
                        std::string full = dir + "/" + soName;
                        if (!llvm::sys::DynamicLibrary::LoadLibraryPermanently(full.c_str(), &err)) {
                            LOG_DEBUG("JIT: loaded " + full);
                            return;
                        }
                        // Try versioned names: libfoo.so.9 … libfoo.so.1
                        for (int32_t v = 9; v >= 1; --v) {
                            std::string vfull = full + "." + std::to_string(v);
                            if (!llvm::sys::DynamicLibrary::LoadLibraryPermanently(vfull.c_str(), &err)) {
                                LOG_DEBUG("JIT: loaded " + vfull);
                                return;
                            }
                        }
                    }
                    if (!llvm::sys::DynamicLibrary::LoadLibraryPermanently(soName.c_str(), &err)) {
                        LOG_DEBUG("JIT: loaded " + soName);
                        return;
                    }
                    LOG_DEBUG("JIT: could not load " + soName + ": " + err);
                };

                if (ecfg["linker"] && ecfg["linker"]["libraries"]) {
                    const YAML::Node libNodes = ecfg["linker"]["libraries"];
                    for (const auto& lib : libNodes) {
                        std::string libName = lib.as<std::string>();
                        // Convert short name → full .so name: "SDL2" → "libSDL2.so"
                        tryLoad("lib" + libName + ".so");
                    }
                }
            } catch (...) {
                LOG_DEBUG("JIT: could not parse exodus.json for library preloading");
            }
        }
        // Also expose dlopen/dlsym so sys.load_lib/load_sym work at JIT time
        llvm::sys::DynamicLibrary::AddSymbol("dlopen",  jitSymbolAddress(&dlopen));
        llvm::sys::DynamicLibrary::AddSymbol("dlsym",   jitSymbolAddress(&dlsym));
    }
    
    // Explicitly add malloc/free
    // oculus-ignore OC-0162, OC-0366: JIT-compiled code binds the C library symbol itself, not a call
    llvm::sys::DynamicLibrary::AddSymbol("malloc", jitSymbolAddress(&malloc));
    // oculus-ignore OC-0162, OC-0366: JIT-compiled code binds the C library symbol itself, not a call
    llvm::sys::DynamicLibrary::AddSymbol("free", jitSymbolAddress(&free));
    // oculus-ignore OC-0364: JIT-compiled code binds the C library symbol itself, not a call
    llvm::sys::DynamicLibrary::AddSymbol("strlen", jitSymbolAddress(&strlen));
    // oculus-ignore OC-0364: JIT-compiled code binds the C library symbol itself, not a call
    llvm::sys::DynamicLibrary::AddSymbol("strcpy", jitSymbolAddress(&strcpy));
    // oculus-ignore OC-0364: JIT-compiled code binds the C library symbol itself, not a call
    llvm::sys::DynamicLibrary::AddSymbol("strcat", jitSymbolAddress(&strcat));
    // oculus-ignore OC-0167: JIT-compiled code binds the C library symbol itself, not a call
    llvm::sys::DynamicLibrary::AddSymbol("sprintf", jitSymbolAddress(&sprintf));
    // oculus-ignore OC-0364: JIT-compiled code binds the C library symbol itself, not a call
    llvm::sys::DynamicLibrary::AddSymbol("strcmp", jitSymbolAddress(&strcmp));
    llvm::sys::DynamicLibrary::AddSymbol("atoi",   jitSymbolAddress(&atoi));
    llvm::sys::DynamicLibrary::AddSymbol("fdopen", jitSymbolAddress(&fdopen));
    
    // Trace runtime symbols (AIML_TRACE)
    aiml_trace_init();  // read AIML_TRACE env var now, before any JIT code runs
    llvm::sys::DynamicLibrary::AddSymbol("aiml_trace_init_baked", jitSymbolAddress(&aiml_trace_init_baked));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_trace_active",     jitSymbolAddress(&aiml_trace_active));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_trace",            jitSymbolAddress(&aiml_trace));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_trace_format",     jitSymbolAddress(&aiml_trace_format));
    // AIML_MEM_DIFF: resolve the compiler-baked activation + dump entry points for JIT (aiml -r).
    llvm::sys::DynamicLibrary::AddSymbol("aiml_memdiff_init_baked", jitSymbolAddress(&aiml_memdiff_init_baked));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_sys_mem_diff",       jitSymbolAddress(&aiml_sys_mem_diff));

    // sys.arg_dump runtime
    llvm::sys::DynamicLibrary::AddSymbol("aiml_arg_dump_impl", jitSymbolAddress(&aiml_arg_dump_impl));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_arg_dump_impl2", jitSymbolAddress(&aiml_arg_dump_impl2));

    // binary io runtime
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_open_binary", jitSymbolAddress(&aiml_io_open_binary));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_close",       jitSymbolAddress(&aiml_io_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_tell",        jitSymbolAddress(&aiml_io_tell));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_seek",        jitSymbolAddress(&aiml_io_seek));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_skip",        jitSymbolAddress(&aiml_io_skip));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_eof",         jitSymbolAddress(&aiml_io_eof));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_u8",     jitSymbolAddress(&aiml_io_read_u8));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_bool",   jitSymbolAddress(&aiml_io_read_bool));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_i32_le", jitSymbolAddress(&aiml_io_read_i32_le));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_u32_le", jitSymbolAddress(&aiml_io_read_u32_le));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_i64_le", jitSymbolAddress(&aiml_io_read_i64_le));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_f32_le", jitSymbolAddress(&aiml_io_read_f32_le));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_f64_le", jitSymbolAddress(&aiml_io_read_f64_le));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_cstring",jitSymbolAddress(&aiml_io_read_cstring));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_bytes",          jitSymbolAddress(&aiml_io_read_bytes));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_at",             jitSymbolAddress(&aiml_io_read_at));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_buf_free",            jitSymbolAddress(&aiml_io_buf_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_f32_array_fill", jitSymbolAddress(&aiml_io_read_f32_array_fill));

    // Runtime Library Symbols
    llvm::sys::DynamicLibrary::AddSymbol("time_now_ms", jitSymbolAddress(&time_now_ms));
    llvm::sys::DynamicLibrary::AddSymbol("time_mono_ms", jitSymbolAddress(&time_mono_ms));
    llvm::sys::DynamicLibrary::AddSymbol("time_sleep_ms", jitSymbolAddress(&time_sleep_ms));
    llvm::sys::DynamicLibrary::AddSymbol("sys_exe_runtime", jitSymbolAddress(&sys_exe_runtime));

    // Memory limit / usage
    llvm::sys::DynamicLibrary::AddSymbol("aiml_lock_init",     jitSymbolAddress(&aiml_lock_init));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_lock_acquire",  jitSymbolAddress(&aiml_lock_acquire));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_lock_release",  jitSymbolAddress(&aiml_lock_release));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_sys_mem_limit", jitSymbolAddress(&aiml_sys_mem_limit));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_sys_mem_usage", jitSymbolAddress(&aiml_sys_mem_usage));

    // Path runtime symbols
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_intern",      jitSymbolAddress(&aiml_path_intern));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_join",        jitSymbolAddress(&aiml_path_join));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_parent",      jitSymbolAddress(&aiml_path_parent));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_name",        jitSymbolAddress(&aiml_path_name));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_stem",        jitSymbolAddress(&aiml_path_stem));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_extension",   jitSymbolAddress(&aiml_path_extension));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_root",        jitSymbolAddress(&aiml_path_root));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_is_absolute", jitSymbolAddress(&aiml_path_is_absolute));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_is_relative", jitSymbolAddress(&aiml_path_is_relative));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_is_empty",    jitSymbolAddress(&aiml_path_is_empty));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_depth",       jitSymbolAddress(&aiml_path_depth));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_relative_to", jitSymbolAddress(&aiml_path_relative_to));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_safe_join",   jitSymbolAddress(&aiml_path_safe_join));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_to_string",   jitSymbolAddress(&aiml_path_to_string));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_home",        jitSymbolAddress(&aiml_path_home));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_temp_dir",    jitSymbolAddress(&aiml_path_temp_dir));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_cwd",         jitSymbolAddress(&aiml_path_cwd));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_current_exe", jitSymbolAddress(&aiml_path_current_exe));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_path_config_dir",  jitSymbolAddress(&aiml_path_config_dir));
    // YAML document symbols
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_parse", jitSymbolAddress(&aiml_yaml_parse));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_parse_file", jitSymbolAddress(&aiml_yaml_parse_file));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_error", jitSymbolAddress(&aiml_yaml_error));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_free", jitSymbolAddress(&aiml_yaml_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_root", jitSymbolAddress(&aiml_yaml_root));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_kind", jitSymbolAddress(&aiml_yaml_kind));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_size", jitSymbolAddress(&aiml_yaml_size));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_scalar", jitSymbolAddress(&aiml_yaml_scalar));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_line", jitSymbolAddress(&aiml_yaml_line));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_column", jitSymbolAddress(&aiml_yaml_column));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_dump", jitSymbolAddress(&aiml_yaml_dump));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_item", jitSymbolAddress(&aiml_yaml_item));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_key", jitSymbolAddress(&aiml_yaml_key));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_value", jitSymbolAddress(&aiml_yaml_value));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_yaml_get", jitSymbolAddress(&aiml_yaml_get));

    // IO / filesystem symbols
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_exists",     jitSymbolAddress(&aiml_io_exists));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_is_dir",     jitSymbolAddress(&aiml_io_is_dir));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_is_file",    jitSymbolAddress(&aiml_io_is_file));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_file_size",  jitSymbolAddress(&aiml_io_file_size));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_mkdir",      jitSymbolAddress(&aiml_io_mkdir));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_mkdir_all",  jitSymbolAddress(&aiml_io_mkdir_all));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_remove",     jitSymbolAddress(&aiml_io_remove));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_remove_all", jitSymbolAddress(&aiml_io_remove_all));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_rename",     jitSymbolAddress(&aiml_io_rename));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_read_file",      jitSymbolAddress(&aiml_io_read_file));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_write_file",     jitSymbolAddress(&aiml_io_write_file));
    // identity builtins (spec/67)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_b64_encode", jitSymbolAddress(&aiml_b64_encode));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_b64_encode_str", jitSymbolAddress(&aiml_b64_encode_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_b64_decode_buf", jitSymbolAddress(&aiml_b64_decode_buf));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_b64_decode_str", jitSymbolAddress(&aiml_b64_decode_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_open", jitSymbolAddress(&aiml_ldap_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_start_tls", jitSymbolAddress(&aiml_ldap_start_tls));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_bind", jitSymbolAddress(&aiml_ldap_bind));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_search_dns_fill", jitSymbolAddress(&aiml_ldap_search_dns_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_attr_values_fill", jitSymbolAddress(&aiml_ldap_attr_values_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_error", jitSymbolAddress(&aiml_ldap_error));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_set_timeout", jitSymbolAddress(&aiml_ldap_set_timeout));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_close", jitSymbolAddress(&aiml_ldap_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_escape_filter", jitSymbolAddress(&aiml_ldap_escape_filter));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ldap_escape_dn", jitSymbolAddress(&aiml_ldap_escape_dn));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_saml_authn_request_url", jitSymbolAddress(&aiml_saml_authn_request_url));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_saml_new_request_id", jitSymbolAddress(&aiml_saml_new_request_id));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_saml_verify_response", jitSymbolAddress(&aiml_saml_verify_response));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_saml_set_clock_skew", jitSymbolAddress(&aiml_saml_set_clock_skew));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_x509_new_key", jitSymbolAddress(&aiml_x509_new_key));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_x509_csr", jitSymbolAddress(&aiml_x509_csr));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_x509_new_ca", jitSymbolAddress(&aiml_x509_new_ca));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_x509_sign_csr", jitSymbolAddress(&aiml_x509_sign_csr));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_x509_info", jitSymbolAddress(&aiml_x509_info));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_x509_peer_map", jitSymbolAddress(&aiml_x509_peer_map));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_write_file_buf", jitSymbolAddress(&aiml_io_write_file_buf));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_append_from",    jitSymbolAddress(&aiml_io_append_from));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_list_dir_fill",  jitSymbolAddress(&aiml_io_list_dir_fill));

    // String builtins (lower, trim, replace, split)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_lower",         jitSymbolAddress(&aiml_str_lower));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_trim",          jitSymbolAddress(&aiml_str_trim));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_replace",       jitSymbolAddress(&aiml_str_replace));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_split_fill",    jitSymbolAddress(&aiml_str_split_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_parse_i32",    jitSymbolAddress(&aiml_str_parse_i32));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_parse_f32",    jitSymbolAddress(&aiml_str_parse_f32));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_parse_f64",    jitSymbolAddress(&aiml_str_parse_f64));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_sys_format_fixed", jitSymbolAddress(&aiml_sys_format_fixed));
    // spec/61 §7 managed string-local assignment helpers (called only from generated code →
    // register + reference so they resolve in JIT and are not stripped from the binary).
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_empty",        jitSymbolAddress(&aiml_str_empty));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_assign_copy",  jitSymbolAddress(&aiml_str_assign_copy));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_assign_move",  jitSymbolAddress(&aiml_str_assign_move));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_str_take_local",   jitSymbolAddress(&aiml_str_take_local));

    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_can_read",       jitSymbolAddress(&aiml_io_can_read));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_can_write",      jitSymbolAddress(&aiml_io_can_write));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_io_can_exec",       jitSymbolAddress(&aiml_io_can_exec));

    // net namespace (POSIX sockets)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_socket",       jitSymbolAddress(&aiml_net_socket));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_connect",      jitSymbolAddress(&aiml_net_connect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_bind",         jitSymbolAddress(&aiml_net_bind));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_listen",       jitSymbolAddress(&aiml_net_listen));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_accept",       jitSymbolAddress(&aiml_net_accept));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_send",         jitSymbolAddress(&aiml_net_send));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_recv",         jitSymbolAddress(&aiml_net_recv));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_send_string",  jitSymbolAddress(&aiml_net_send_string));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_recv_string",  jitSymbolAddress(&aiml_net_recv_string));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_close",        jitSymbolAddress(&aiml_net_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_fd",           jitSymbolAddress(&aiml_net_fd));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_net_set_timeout",  jitSymbolAddress(&aiml_net_set_timeout));

    // tls namespace (OpenSSL TLS sockets)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_socket",          jitSymbolAddress(&aiml_tls_socket));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_connect",         jitSymbolAddress(&aiml_tls_connect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_bind",            jitSymbolAddress(&aiml_tls_bind));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_listen",          jitSymbolAddress(&aiml_tls_listen));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_accept",          jitSymbolAddress(&aiml_tls_accept));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_send",            jitSymbolAddress(&aiml_tls_send));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_recv",            jitSymbolAddress(&aiml_tls_recv));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_send_string",     jitSymbolAddress(&aiml_tls_send_string));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_recv_string",     jitSymbolAddress(&aiml_tls_recv_string));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_close",           jitSymbolAddress(&aiml_tls_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_fd",              jitSymbolAddress(&aiml_tls_fd));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_set_timeout",     jitSymbolAddress(&aiml_tls_set_timeout));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_set_cert",        jitSymbolAddress(&aiml_tls_set_cert));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_set_ca",          jitSymbolAddress(&aiml_tls_set_ca));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_set_verify",      jitSymbolAddress(&aiml_tls_set_verify));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_peer_cert_cn",    jitSymbolAddress(&aiml_tls_peer_cert_cn));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tls_peer_cert_valid", jitSymbolAddress(&aiml_tls_peer_cert_valid));

    // ws/wss namespace (WebSocket — RFC 6455, from scratch)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_connect",      jitSymbolAddress(&aiml_ws_connect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_wss_connect",     jitSymbolAddress(&aiml_wss_connect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_server",       jitSymbolAddress(&aiml_ws_server));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_wss_server",      jitSymbolAddress(&aiml_wss_server));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_accept",       jitSymbolAddress(&aiml_ws_accept));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_send",         jitSymbolAddress(&aiml_ws_send));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_send_binary",  jitSymbolAddress(&aiml_ws_send_binary));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_recv",         jitSymbolAddress(&aiml_ws_recv));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_ping",         jitSymbolAddress(&aiml_ws_ping));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_close",        jitSymbolAddress(&aiml_ws_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_fd",              jitSymbolAddress(&aiml_ws_fd));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_poll",            jitSymbolAddress(&aiml_ws_poll));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_poll_listener",   jitSymbolAddress(&aiml_ws_poll_listener));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ws_set_timeout",     jitSymbolAddress(&aiml_ws_set_timeout));

    // db namespace (AionDB)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_open",          jitSymbolAddress(&aiml_db_store_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_insert",        jitSymbolAddress(&aiml_db_store_insert));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_update",        jitSymbolAddress(&aiml_db_store_update));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_get",           jitSymbolAddress(&aiml_db_store_get));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_get_by_key",    jitSymbolAddress(&aiml_db_store_get_by_key));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_delete",        jitSymbolAddress(&aiml_db_store_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_len",           jitSymbolAddress(&aiml_db_store_len));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_open_persist",  jitSymbolAddress(&aiml_db_store_open_persist));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_open_typed_persist",jitSymbolAddress(&aiml_db_store_open_typed_persist));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_checkpoint",    jitSymbolAddress(&aiml_db_store_checkpoint));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_checkpoint_all",      jitSymbolAddress(&aiml_db_checkpoint_all));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_open_col",      jitSymbolAddress(&aiml_db_store_open_col));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_open",             jitSymbolAddress(&aiml_db_kv_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_open_persist",     jitSymbolAddress(&aiml_db_kv_open_persist));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_open_typed",        jitSymbolAddress(&aiml_db_kv_open_typed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_open_typed_persist",jitSymbolAddress(&aiml_db_kv_open_typed_persist));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_layout",            jitSymbolAddress(&aiml_db_kv_layout));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_checkpoint",       jitSymbolAddress(&aiml_db_kv_checkpoint));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_reload",           jitSymbolAddress(&aiml_db_kv_reload));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_set",              jitSymbolAddress(&aiml_db_kv_set));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_get",              jitSymbolAddress(&aiml_db_kv_get));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_get_copy",         jitSymbolAddress(&aiml_db_kv_get_copy));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ser_deep_copy",          jitSymbolAddress(&aiml_ser_deep_copy));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_has",              jitSymbolAddress(&aiml_db_kv_has));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_len",              jitSymbolAddress(&aiml_db_kv_len));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_delete",           jitSymbolAddress(&aiml_db_kv_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_clear",            jitSymbolAddress(&aiml_db_kv_clear));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_evict",           jitSymbolAddress(&aiml_db_kv_evict));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_set_path",           jitSymbolAddress(&aiml_db_set_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_get_path",           jitSymbolAddress(&aiml_db_get_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_set_blob",        jitSymbolAddress(&aiml_db_kv_set_blob));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_get_blob",        jitSymbolAddress(&aiml_db_kv_get_blob));
    // Secondary index (db_indexed)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_index_open_for_kv",  jitSymbolAddress(&aiml_db_index_open_for_kv));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_index_lookup",       jitSymbolAddress(&aiml_db_index_lookup));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_index_add",          jitSymbolAddress(&aiml_db_index_add));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_index_remove",       jitSymbolAddress(&aiml_db_index_remove));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_index_findings",     jitSymbolAddress(&aiml_db_index_findings));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_index_finding",      jitSymbolAddress(&aiml_db_index_finding));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_index_backfill",     jitSymbolAddress(&aiml_db_index_backfill));
    // Asset Registry (spec/22)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_get_texture",     jitSymbolAddress(&aiml_asset_get_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_texture_cache_count", jitSymbolAddress(&aiml_asset_texture_cache_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_register_path", jitSymbolAddress(&aiml_asset_lease_register_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_unregister_path", jitSymbolAddress(&aiml_asset_lease_unregister_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_acquire", jitSymbolAddress(&aiml_asset_lease_acquire));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_acquire_path", jitSymbolAddress(&aiml_asset_lease_acquire_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_bind", jitSymbolAddress(&aiml_asset_lease_bind));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_release", jitSymbolAddress(&aiml_asset_lease_release));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_evict", jitSymbolAddress(&aiml_asset_lease_evict));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_cache_bytes", jitSymbolAddress(&aiml_asset_lease_cache_bytes));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_cache_entries", jitSymbolAddress(&aiml_asset_lease_cache_entries));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_lease_cache_close", jitSymbolAddress(&aiml_asset_lease_cache_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_get_sfx",         jitSymbolAddress(&aiml_asset_get_sfx));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_get_music",       jitSymbolAddress(&aiml_asset_get_music));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_read_data",       jitSymbolAddress(&aiml_asset_read_data));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_get_font",        jitSymbolAddress(&aiml_asset_get_font));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_mesh_path",      jitSymbolAddress(&aiml_asset_mesh_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_init_runtime",    jitSymbolAddress(&aiml_asset_init_runtime));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_runtime_register",jitSymbolAddress(&aiml_asset_runtime_register));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_asset_runtime_register_venv",jitSymbolAddress(&aiml_asset_runtime_register_venv));
    // Iterator
    llvm::sys::DynamicLibrary::AddSymbol("aiml_iter_create_kv",        jitSymbolAddress(&aiml_iter_create_kv));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_iter_next",             jitSymbolAddress(&aiml_iter_next));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_iter_has_next",         jitSymbolAddress(&aiml_iter_has_next));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_iter_reset",            jitSymbolAddress(&aiml_iter_reset));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_iter_free",             jitSymbolAddress(&aiml_iter_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_vec_open",            jitSymbolAddress(&aiml_db_vec_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_vec_open_persist",   jitSymbolAddress(&aiml_db_vec_open_persist));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_vec_set",             jitSymbolAddress(&aiml_db_vec_set));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_vec_delete",          jitSymbolAddress(&aiml_db_vec_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_kv_keys_fill",        jitSymbolAddress(&aiml_db_kv_keys_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_vec_search",          jitSymbolAddress(&aiml_db_vec_search));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_vec_search_checked",  jitSymbolAddress(&aiml_db_vec_search_checked));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_open", jitSymbolAddress(&aiml_db_tx_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_close", jitSymbolAddress(&aiml_db_tx_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_checkpoint", jitSymbolAddress(&aiml_db_tx_checkpoint));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_begin", jitSymbolAddress(&aiml_db_tx_begin));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_set", jitSymbolAddress(&aiml_db_tx_set));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_insert_if_absent", jitSymbolAddress(&aiml_db_tx_insert_if_absent));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_compare_exchange", jitSymbolAddress(&aiml_db_tx_compare_exchange));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_delete", jitSymbolAddress(&aiml_db_tx_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_has", jitSymbolAddress(&aiml_db_tx_has));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_get", jitSymbolAddress(&aiml_db_tx_get));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_commit", jitSymbolAddress(&aiml_db_tx_commit));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_tx_rollback", jitSymbolAddress(&aiml_db_tx_rollback));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_vec_checkpoint",     jitSymbolAddress(&aiml_db_vec_checkpoint));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_vec_len",             jitSymbolAddress(&aiml_db_vec_len));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_ts_open",             jitSymbolAddress(&aiml_db_ts_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_ts_open_persist",     jitSymbolAddress(&aiml_db_ts_open_persist));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_ts_checkpoint",       jitSymbolAddress(&aiml_db_ts_checkpoint));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_ts_append",           jitSymbolAddress(&aiml_db_ts_append));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_ts_at",               jitSymbolAddress(&aiml_db_ts_at));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_ts_range",            jitSymbolAddress(&aiml_db_ts_range));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_ts_len",              jitSymbolAddress(&aiml_db_ts_len));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_total",         jitSymbolAddress(&aiml_db_store_total));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_is_active",     jitSymbolAddress(&aiml_db_store_is_active));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_get_ptr",       jitSymbolAddress(&aiml_db_store_get_ptr));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_db_store_query",         jitSymbolAddress(&aiml_db_store_query));

    // HTTP runtime
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_parse",              jitSymbolAddress(&aiml_url_parse));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_to_string",          jitSymbolAddress(&aiml_url_to_string));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_is_https",           jitSymbolAddress(&aiml_url_is_https));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_protocol",           jitSymbolAddress(&aiml_url_protocol));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_host",               jitSymbolAddress(&aiml_url_host));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_path",               jitSymbolAddress(&aiml_url_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_fragment",           jitSymbolAddress(&aiml_url_fragment));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_port",               jitSymbolAddress(&aiml_url_port));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_get_param",          jitSymbolAddress(&aiml_url_get_param));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_credential",         jitSymbolAddress(&aiml_url_credential));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_cred_user",          jitSymbolAddress(&aiml_url_cred_user));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_url_cred_pass",          jitSymbolAddress(&aiml_url_cred_pass));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_map_new",           jitSymbolAddress(&aiml_http_map_new));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_map_put",           jitSymbolAddress(&aiml_http_map_put));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_map_get",           jitSymbolAddress(&aiml_http_map_get));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_header_put",        jitSymbolAddress(&aiml_http_header_put));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_header_get",        jitSymbolAddress(&aiml_http_header_get));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_map_len",           jitSymbolAddress(&aiml_http_map_len));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_map_free",          jitSymbolAddress(&aiml_http_map_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_get",               jitSymbolAddress(&aiml_http_get));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_post",              jitSymbolAddress(&aiml_http_post));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_put",               jitSymbolAddress(&aiml_http_put));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_delete",            jitSymbolAddress(&aiml_http_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_head",              jitSymbolAddress(&aiml_http_head));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_new_request",       jitSymbolAddress(&aiml_http_new_request));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_client_new",        jitSymbolAddress(&aiml_http_client_new));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_client_send",       jitSymbolAddress(&aiml_http_client_send));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_status",       jitSymbolAddress(&aiml_http_resp_status));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_ok",           jitSymbolAddress(&aiml_http_resp_ok));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_headers",      jitSymbolAddress(&aiml_http_resp_headers));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_body",         jitSymbolAddress(&aiml_http_resp_body));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_free",         jitSymbolAddress(&aiml_http_resp_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_send",         jitSymbolAddress(&aiml_http_resp_send));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_write",        jitSymbolAddress(&aiml_http_resp_write));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_write_bytes",  jitSymbolAddress(&aiml_http_resp_write_bytes));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_flush",        jitSymbolAddress(&aiml_http_resp_flush));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_close",        jitSymbolAddress(&aiml_http_resp_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_set_status",   jitSymbolAddress(&aiml_http_resp_set_status));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_set_body",     jitSymbolAddress(&aiml_http_resp_set_body));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_set_body_file", jitSymbolAddress(&aiml_http_resp_set_body_file));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_set_body_bytes",jitSymbolAddress(&aiml_http_resp_set_body_bytes));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_resp_get_headers",  jitSymbolAddress(&aiml_http_resp_get_headers));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_method",        jitSymbolAddress(&aiml_http_req_method));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_path",          jitSymbolAddress(&aiml_http_req_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_body",          jitSymbolAddress(&aiml_http_req_body));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_body_path",     jitSymbolAddress(&aiml_http_req_body_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_body_len",      jitSymbolAddress(&aiml_http_req_body_len));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_set_spool",  jitSymbolAddress(&aiml_http_server_set_spool));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_body_bytes",    jitSymbolAddress(&aiml_http_req_body_bytes));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_set_max_body", jitSymbolAddress(&aiml_http_server_set_max_body));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_map_to_handle",     jitSymbolAddress(&aiml_http_map_to_handle));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_str_managed",       jitSymbolAddress(&aiml_http_str_managed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_str_adopt",         jitSymbolAddress(&aiml_http_str_adopt));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_url",           jitSymbolAddress(&aiml_http_req_url));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_params",        jitSymbolAddress(&aiml_http_req_params));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_cookies",       jitSymbolAddress(&aiml_http_req_cookies));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_header",        jitSymbolAddress(&aiml_http_req_header));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_req_cookie",        jitSymbolAddress(&aiml_http_req_cookie));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_client_set_body",   jitSymbolAddress(&aiml_http_client_set_body));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_client_set_timeout",jitSymbolAddress(&aiml_http_client_set_timeout));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_client_set_stream", jitSymbolAddress(&aiml_http_client_set_stream));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_client_get_headers",jitSymbolAddress(&aiml_http_client_get_headers));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server",            jitSymbolAddress(&aiml_http_server));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_tls",        jitSymbolAddress(&aiml_http_server_tls));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_route",      jitSymbolAddress(&aiml_http_server_route));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_use",        jitSymbolAddress(&aiml_http_server_use));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_group",      jitSymbolAddress(&aiml_http_server_group));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_set_header", jitSymbolAddress(&aiml_http_server_set_header));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_start",      jitSymbolAddress(&aiml_http_server_start));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_start_async",jitSymbolAddress(&aiml_http_server_start_async));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_stop",       jitSymbolAddress(&aiml_http_server_stop));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_server_filesystem", jitSymbolAddress(&aiml_http_server_filesystem));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_route_route",       jitSymbolAddress(&aiml_http_route_route));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_route_use",         jitSymbolAddress(&aiml_http_route_use));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_route_group",       jitSymbolAddress(&aiml_http_route_group));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_http_route_filesystem",  jitSymbolAddress(&aiml_http_route_filesystem));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_fs_options_new",         jitSymbolAddress(&aiml_fs_options_new));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_fs_options_set_index",   jitSymbolAddress(&aiml_fs_options_set_index));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_fs_options_set_spa",     jitSymbolAddress(&aiml_fs_options_set_spa));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_fs_options_set_cache_max_age",jitSymbolAddress(&aiml_fs_options_set_cache_max_age));

    // llvm::sys::DynamicLibrary::AddSymbol("stderr", jitSymbolAddress(&stderr)); // Removed to avoid macro issues for now

    // ── tensor namespace (tensor_runtime.h) ─────────────────────────────
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_arena_init",       jitSymbolAddress(&aiml_tensor_arena_init));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_arena_free",       jitSymbolAddress(&aiml_tensor_arena_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_kv_evict",        jitSymbolAddress(&aiml_tensor_kv_evict));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_zeros",            jitSymbolAddress(&aiml_tensor_zeros));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_ones",             jitSymbolAddress(&aiml_tensor_ones));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_randn",            jitSymbolAddress(&aiml_tensor_randn));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_seed",             jitSymbolAddress(&aiml_tensor_seed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_keep",             jitSymbolAddress(&aiml_tensor_keep));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_from_data",        jitSymbolAddress(&aiml_tensor_from_data));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_clone",            jitSymbolAddress(&aiml_tensor_clone));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_free",             jitSymbolAddress(&aiml_tensor_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_get_flat",         jitSymbolAddress(&aiml_tensor_get_flat));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_set_flat",         jitSymbolAddress(&aiml_tensor_set_flat));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_item",             jitSymbolAddress(&aiml_tensor_item));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_shape",            jitSymbolAddress(&aiml_tensor_shape));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_ndim",             jitSymbolAddress(&aiml_tensor_ndim));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_size",             jitSymbolAddress(&aiml_tensor_size));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_data_ptr",         jitSymbolAddress(&aiml_tensor_data_ptr));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_reshape",          jitSymbolAddress(&aiml_tensor_reshape));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_transpose",        jitSymbolAddress(&aiml_tensor_transpose));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_slice",            jitSymbolAddress(&aiml_tensor_slice));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_add",              jitSymbolAddress(&aiml_tensor_add));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_sub",              jitSymbolAddress(&aiml_tensor_sub));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_mul",              jitSymbolAddress(&aiml_tensor_mul));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_mul_scalar",       jitSymbolAddress(&aiml_tensor_mul_scalar));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_neg",              jitSymbolAddress(&aiml_tensor_neg));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_matmul",           jitSymbolAddress(&aiml_tensor_matmul));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_sum",              jitSymbolAddress(&aiml_tensor_sum));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_mean",             jitSymbolAddress(&aiml_tensor_mean));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_exp",              jitSymbolAddress(&aiml_tensor_exp));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_log_op",           jitSymbolAddress(&aiml_tensor_log_op));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_tanh_op",          jitSymbolAddress(&aiml_tensor_tanh_op));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_relu",             jitSymbolAddress(&aiml_tensor_relu));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_gelu",             jitSymbolAddress(&aiml_tensor_gelu));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_softmax",          jitSymbolAddress(&aiml_tensor_softmax));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_log_softmax",      jitSymbolAddress(&aiml_tensor_log_softmax));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_layer_norm",       jitSymbolAddress(&aiml_tensor_layer_norm));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_embedding_lookup", jitSymbolAddress(&aiml_tensor_embedding_lookup));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_cross_entropy",    jitSymbolAddress(&aiml_tensor_cross_entropy));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_weighted_cross_entropy", jitSymbolAddress(&aiml_tensor_weighted_cross_entropy));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_fma_inplace",      jitSymbolAddress(&aiml_tensor_fma_inplace));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_fma_sq_inplace",  jitSymbolAddress(&aiml_tensor_fma_sq_inplace));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_fma_abs_inplace", jitSymbolAddress(&aiml_tensor_fma_abs_inplace));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_abs",             jitSymbolAddress(&aiml_tensor_abs));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_sign",            jitSymbolAddress(&aiml_tensor_sign));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_step",            jitSymbolAddress(&aiml_tensor_step));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_argmax_scalar",    jitSymbolAddress(&aiml_tensor_argmax_scalar));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_argmax",           jitSymbolAddress(&aiml_tensor_argmax));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_set_requires_grad",jitSymbolAddress(&aiml_tensor_set_requires_grad));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_requires_grad",    jitSymbolAddress(&aiml_tensor_requires_grad));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_grad",             jitSymbolAddress(&aiml_tensor_grad));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_zero_grad",        jitSymbolAddress(&aiml_tensor_zero_grad));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_begin_graph",      jitSymbolAddress(&aiml_tensor_begin_graph));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_backward",         jitSymbolAddress(&aiml_tensor_backward));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_thread_cleanup",   jitSymbolAddress(&aiml_tensor_thread_cleanup));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_no_grad_begin",    jitSymbolAddress(&aiml_tensor_no_grad_begin));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_no_grad_end",      jitSymbolAddress(&aiml_tensor_no_grad_end));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_adam_step",        jitSymbolAddress(&aiml_tensor_adam_step));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_print",            jitSymbolAddress(&aiml_tensor_print));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_fill",             jitSymbolAddress(&aiml_tensor_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_sha256",           jitSymbolAddress(&aiml_tensor_sha256));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_concat",           jitSymbolAddress(&aiml_tensor_concat));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_causal_mask",      jitSymbolAddress(&aiml_tensor_causal_mask));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_save",              jitSymbolAddress(&aiml_tensor_save));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_tensor_load",              jitSymbolAddress(&aiml_tensor_load));

    // ── math namespace C runtime ─────────────────────────────────────────
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_add",       jitSymbolAddress(&aiml_math_vec2_add));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_sub",       jitSymbolAddress(&aiml_math_vec2_sub));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_mul",       jitSymbolAddress(&aiml_math_vec2_mul));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_scale",     jitSymbolAddress(&aiml_math_vec2_scale));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_div",       jitSymbolAddress(&aiml_math_vec2_div));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_neg",       jitSymbolAddress(&aiml_math_vec2_neg));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_dot",       jitSymbolAddress(&aiml_math_vec2_dot));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_length",    jitSymbolAddress(&aiml_math_vec2_length));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_length_sq", jitSymbolAddress(&aiml_math_vec2_length_sq));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_normalize", jitSymbolAddress(&aiml_math_vec2_normalize));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_lerp",      jitSymbolAddress(&aiml_math_vec2_lerp));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_distance",  jitSymbolAddress(&aiml_math_vec2_distance));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_angle",     jitSymbolAddress(&aiml_math_vec2_angle));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_perp",      jitSymbolAddress(&aiml_math_vec2_perp));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_eq",        jitSymbolAddress(&aiml_math_vec2_eq));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_add",       jitSymbolAddress(&aiml_math_vec3_add));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_sub",       jitSymbolAddress(&aiml_math_vec3_sub));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_mul",       jitSymbolAddress(&aiml_math_vec3_mul));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_scale",     jitSymbolAddress(&aiml_math_vec3_scale));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_div",       jitSymbolAddress(&aiml_math_vec3_div));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_neg",       jitSymbolAddress(&aiml_math_vec3_neg));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_dot",       jitSymbolAddress(&aiml_math_vec3_dot));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_cross",     jitSymbolAddress(&aiml_math_vec3_cross));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_length",    jitSymbolAddress(&aiml_math_vec3_length));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_length_sq", jitSymbolAddress(&aiml_math_vec3_length_sq));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_normalize", jitSymbolAddress(&aiml_math_vec3_normalize));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_lerp",      jitSymbolAddress(&aiml_math_vec3_lerp));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_distance",  jitSymbolAddress(&aiml_math_vec3_distance));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_reflect",   jitSymbolAddress(&aiml_math_vec3_reflect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_refract",   jitSymbolAddress(&aiml_math_vec3_refract));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec3_eq",        jitSymbolAddress(&aiml_math_vec3_eq));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec4_add",       jitSymbolAddress(&aiml_math_vec4_add));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec4_sub",       jitSymbolAddress(&aiml_math_vec4_sub));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec4_mul",       jitSymbolAddress(&aiml_math_vec4_mul));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec4_scale",     jitSymbolAddress(&aiml_math_vec4_scale));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec4_div",       jitSymbolAddress(&aiml_math_vec4_div));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec4_neg",       jitSymbolAddress(&aiml_math_vec4_neg));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec4_lerp",      jitSymbolAddress(&aiml_math_vec4_lerp));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec4_eq",        jitSymbolAddress(&aiml_math_vec4_eq));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_identity",     jitSymbolAddress(&aiml_math_quat_identity));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_axis_angle",   jitSymbolAddress(&aiml_math_quat_axis_angle));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_euler",        jitSymbolAddress(&aiml_math_quat_euler));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_mul",          jitSymbolAddress(&aiml_math_quat_mul));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_normalize",    jitSymbolAddress(&aiml_math_quat_normalize));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_inverse",      jitSymbolAddress(&aiml_math_quat_inverse));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_rotate_vec3",  jitSymbolAddress(&aiml_math_quat_rotate_vec3));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_lerp",         jitSymbolAddress(&aiml_math_quat_lerp));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_slerp",        jitSymbolAddress(&aiml_math_quat_slerp));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_quat_to_mat4",      jitSymbolAddress(&aiml_math_quat_to_mat4));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_to_quat",      jitSymbolAddress(&aiml_math_mat4_to_quat));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_identity",     jitSymbolAddress(&aiml_math_mat4_identity));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_mul",          jitSymbolAddress(&aiml_math_mat4_mul));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_mul_vec4",     jitSymbolAddress(&aiml_math_mat4_mul_vec4));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_translate",    jitSymbolAddress(&aiml_math_mat4_translate));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_rotate",       jitSymbolAddress(&aiml_math_mat4_rotate));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_rotate_x",     jitSymbolAddress(&aiml_math_mat4_rotate_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_rotate_y",     jitSymbolAddress(&aiml_math_mat4_rotate_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_rotate_z",     jitSymbolAddress(&aiml_math_mat4_rotate_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_scale",        jitSymbolAddress(&aiml_math_mat4_scale));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_perspective",  jitSymbolAddress(&aiml_math_mat4_perspective));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_ortho",        jitSymbolAddress(&aiml_math_mat4_ortho));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_lookat",       jitSymbolAddress(&aiml_math_mat4_lookat));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_inverse",      jitSymbolAddress(&aiml_math_mat4_inverse));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_transpose",    jitSymbolAddress(&aiml_math_mat4_transpose));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_to_buffer",    jitSymbolAddress(&aiml_math_mat4_to_buffer));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_get",          jitSymbolAddress(&aiml_math_mat4_get));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_mat4_set",          jitSymbolAddress(&aiml_math_mat4_set));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_ivec2_add",         jitSymbolAddress(&aiml_math_ivec2_add));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_ivec2_div",         jitSymbolAddress(&aiml_math_ivec2_div));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_ivec2_to_vec2",     jitSymbolAddress(&aiml_math_ivec2_to_vec2));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_vec2_to_ivec2",     jitSymbolAddress(&aiml_math_vec2_to_ivec2));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_ivec3_add",         jitSymbolAddress(&aiml_math_ivec3_add));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_fmin_list",         jitSymbolAddress(&aiml_math_fmin_list));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_fmax_list",         jitSymbolAddress(&aiml_math_fmax_list));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_random_f32",        jitSymbolAddress(&aiml_math_random_f32));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_math_random_int",        jitSymbolAddress(&aiml_math_random_int));
    // hash namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_sha256",         jitSymbolAddress(&aiml_hash_sha256));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_sha512",         jitSymbolAddress(&aiml_hash_sha512));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_sha3_256",       jitSymbolAddress(&aiml_hash_sha3_256));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_keccak256",      jitSymbolAddress(&aiml_hash_keccak256));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_ripemd160",      jitSymbolAddress(&aiml_hash_ripemd160));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_blake2b",        jitSymbolAddress(&aiml_hash_blake2b));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_blake2s",        jitSymbolAddress(&aiml_hash_blake2s));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_md5",            jitSymbolAddress(&aiml_hash_md5));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_crc32",          jitSymbolAddress(&aiml_hash_crc32));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_hmac_sha256",    jitSymbolAddress(&aiml_hash_hmac_sha256));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_hmac_sha512",    jitSymbolAddress(&aiml_hash_hmac_sha512));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_sha256_raw",     jitSymbolAddress(&aiml_hash_sha256_raw));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_sha512_raw",     jitSymbolAddress(&aiml_hash_sha512_raw));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_sha3_256_raw",   jitSymbolAddress(&aiml_hash_sha3_256_raw));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_keccak256_raw",  jitSymbolAddress(&aiml_hash_keccak256_raw));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_ripemd160_raw",  jitSymbolAddress(&aiml_hash_ripemd160_raw));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_blake2b_raw",    jitSymbolAddress(&aiml_hash_blake2b_raw));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_hash_hmac_sha256_raw",jitSymbolAddress(&aiml_hash_hmac_sha256_raw));
    // compress namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_gzip",                jitSymbolAddress(&aiml_compress_gzip));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_gunzip",               jitSymbolAddress(&aiml_compress_gunzip));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_gunzip_str",           jitSymbolAddress(&aiml_compress_gunzip_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_deflate",              jitSymbolAddress(&aiml_compress_deflate));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_inflate",              jitSymbolAddress(&aiml_compress_inflate));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_inflate_str",          jitSymbolAddress(&aiml_compress_inflate_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_zlib",                 jitSymbolAddress(&aiml_compress_zlib));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_zlib_decompress",      jitSymbolAddress(&aiml_compress_zlib_decompress));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_zlib_decompress_str",  jitSymbolAddress(&aiml_compress_zlib_decompress_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_brotli",               jitSymbolAddress(&aiml_compress_brotli));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_brotli_decompress",    jitSymbolAddress(&aiml_compress_brotli_decompress));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_brotli_decompress_str",jitSymbolAddress(&aiml_compress_brotli_decompress_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_zstd",                 jitSymbolAddress(&aiml_compress_zstd));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_zstd_decompress",      jitSymbolAddress(&aiml_compress_zstd_decompress));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_zstd_decompress_str",  jitSymbolAddress(&aiml_compress_zstd_decompress_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_lz4",                  jitSymbolAddress(&aiml_compress_lz4));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_lz4_decompress",       jitSymbolAddress(&aiml_compress_lz4_decompress));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_lz4_decompress_str",   jitSymbolAddress(&aiml_compress_lz4_decompress_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_tar_gz",               jitSymbolAddress(&aiml_compress_tar_gz));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_untar_gz",             jitSymbolAddress(&aiml_compress_untar_gz));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_zip",                  jitSymbolAddress(&aiml_compress_zip));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_unzip",                jitSymbolAddress(&aiml_compress_unzip));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_zip_entries_fill",     jitSymbolAddress(&aiml_compress_zip_entries_fill));

    // ZIM archives (spec/33_2 §6)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_open",          jitSymbolAddress(&aiml_zim_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_close",         jitSymbolAddress(&aiml_zim_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_entry_count",   jitSymbolAddress(&aiml_zim_entry_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_article_count", jitSymbolAddress(&aiml_zim_article_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_scan_count",    jitSymbolAddress(&aiml_zim_scan_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_uuid",          jitSymbolAddress(&aiml_zim_uuid));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_metadata",      jitSymbolAddress(&aiml_zim_metadata));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_checksum_ok",   jitSymbolAddress(&aiml_zim_checksum_ok));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_by_path",       jitSymbolAddress(&aiml_zim_by_path));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_by_title",      jitSymbolAddress(&aiml_zim_by_title));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_resolve",       jitSymbolAddress(&aiml_zim_resolve));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_str",           jitSymbolAddress(&aiml_zim_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_content",       jitSymbolAddress(&aiml_zim_content));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_content_str",   jitSymbolAddress(&aiml_zim_content_str));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_scan",          jitSymbolAddress(&aiml_zim_scan));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_cache",         jitSymbolAddress(&aiml_zim_cache));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_last_code",     jitSymbolAddress(&aiml_zim_last_code));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_zim_last_message",  jitSymbolAddress(&aiml_zim_last_message));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_compress_tar_entries_fill",     jitSymbolAddress(&aiml_compress_tar_entries_fill));
    // ai (Spec 51 — native ML acceleration)
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ai_embedding_lookup",       jitSymbolAddress(&aiml_ai_embedding_lookup));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ai_embedding_update",       jitSymbolAddress(&aiml_ai_embedding_update));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ai_dot",                    jitSymbolAddress(&aiml_ai_dot));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_bpe_train_merges",          jitSymbolAddress(&aiml_bpe_train_merges));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_bpe_merge_result_free",     jitSymbolAddress(&aiml_bpe_merge_result_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ai_encode_dense",           jitSymbolAddress(&aiml_ai_encode_dense));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ai_encode_dense_weighted",  jitSymbolAddress(&aiml_ai_encode_dense_weighted));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ai_triplet_loss",           jitSymbolAddress(&aiml_ai_triplet_loss));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ai_triplet_grad",           jitSymbolAddress(&aiml_ai_triplet_grad));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ai_sample_logits",          jitSymbolAddress(&aiml_ai_sample_logits));
    // gltf
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_load",                         jitSymbolAddress(&aiml_gltf_load));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_valid",                  jitSymbolAddress(&aiml_gltf_scene_valid));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_error",                  jitSymbolAddress(&aiml_gltf_scene_error));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_free",                   jitSymbolAddress(&aiml_gltf_scene_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_nodes_fill",             jitSymbolAddress(&aiml_gltf_scene_nodes_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_meshes_fill",            jitSymbolAddress(&aiml_gltf_scene_meshes_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_materials_fill",         jitSymbolAddress(&aiml_gltf_scene_materials_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_animations_fill",        jitSymbolAddress(&aiml_gltf_scene_animations_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_skins_fill",             jitSymbolAddress(&aiml_gltf_scene_skins_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_images_fill",            jitSymbolAddress(&aiml_gltf_scene_images_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_name",                    jitSymbolAddress(&aiml_gltf_node_name));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_translation_x",           jitSymbolAddress(&aiml_gltf_node_translation_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_translation_y",           jitSymbolAddress(&aiml_gltf_node_translation_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_translation_z",           jitSymbolAddress(&aiml_gltf_node_translation_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_rotation_x",              jitSymbolAddress(&aiml_gltf_node_rotation_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_rotation_y",              jitSymbolAddress(&aiml_gltf_node_rotation_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_rotation_z",              jitSymbolAddress(&aiml_gltf_node_rotation_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_rotation_w",              jitSymbolAddress(&aiml_gltf_node_rotation_w));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_scale_x",                 jitSymbolAddress(&aiml_gltf_node_scale_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_scale_y",                 jitSymbolAddress(&aiml_gltf_node_scale_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_scale_z",                 jitSymbolAddress(&aiml_gltf_node_scale_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_mesh",                    jitSymbolAddress(&aiml_gltf_node_mesh));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_skin",                    jitSymbolAddress(&aiml_gltf_node_skin));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_children_fill",           jitSymbolAddress(&aiml_gltf_node_children_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_node_world_matrix",            jitSymbolAddress(&aiml_gltf_node_world_matrix));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mesh_name",                    jitSymbolAddress(&aiml_gltf_mesh_name));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mesh_primitive_count",         jitSymbolAddress(&aiml_gltf_mesh_primitive_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mesh_primitive",               jitSymbolAddress(&aiml_gltf_mesh_primitive));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_node_count",             jitSymbolAddress(&aiml_gltf_scene_node_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_node_at",                jitSymbolAddress(&aiml_gltf_scene_node_at));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_image_count",            jitSymbolAddress(&aiml_gltf_scene_image_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_scene_image_at",               jitSymbolAddress(&aiml_gltf_scene_image_at));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_positions",               jitSymbolAddress(&aiml_gltf_prim_positions));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_normals",                 jitSymbolAddress(&aiml_gltf_prim_normals));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_tangents",                jitSymbolAddress(&aiml_gltf_prim_tangents));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_uvs",                     jitSymbolAddress(&aiml_gltf_prim_uvs));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_colors",                  jitSymbolAddress(&aiml_gltf_prim_colors));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_joints",                  jitSymbolAddress(&aiml_gltf_prim_joints));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_weights",                 jitSymbolAddress(&aiml_gltf_prim_weights));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_indices",                 jitSymbolAddress(&aiml_gltf_prim_indices));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_vertex_count",            jitSymbolAddress(&aiml_gltf_prim_vertex_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_index_count",             jitSymbolAddress(&aiml_gltf_prim_index_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_material",                jitSymbolAddress(&aiml_gltf_prim_material));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_name",                     jitSymbolAddress(&aiml_gltf_mat_name));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_base_color_r",             jitSymbolAddress(&aiml_gltf_mat_base_color_r));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_base_color_g",             jitSymbolAddress(&aiml_gltf_mat_base_color_g));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_base_color_b",             jitSymbolAddress(&aiml_gltf_mat_base_color_b));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_base_color_a",             jitSymbolAddress(&aiml_gltf_mat_base_color_a));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_metallic",                 jitSymbolAddress(&aiml_gltf_mat_metallic));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_roughness",                jitSymbolAddress(&aiml_gltf_mat_roughness));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_emissive_r",               jitSymbolAddress(&aiml_gltf_mat_emissive_r));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_emissive_g",               jitSymbolAddress(&aiml_gltf_mat_emissive_g));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_emissive_b",               jitSymbolAddress(&aiml_gltf_mat_emissive_b));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_base_color_texture",       jitSymbolAddress(&aiml_gltf_mat_base_color_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_normal_texture",           jitSymbolAddress(&aiml_gltf_mat_normal_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_metallic_roughness_texture",jitSymbolAddress(&aiml_gltf_mat_metallic_roughness_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_emissive_texture",         jitSymbolAddress(&aiml_gltf_mat_emissive_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_occlusion_texture",        jitSymbolAddress(&aiml_gltf_mat_occlusion_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_alpha_mode",               jitSymbolAddress(&aiml_gltf_mat_alpha_mode));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_alpha_cutoff",             jitSymbolAddress(&aiml_gltf_mat_alpha_cutoff));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_mat_double_sided",             jitSymbolAddress(&aiml_gltf_mat_double_sided));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_tex_image",                    jitSymbolAddress(&aiml_gltf_tex_image));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_tex_wrap_s",                   jitSymbolAddress(&aiml_gltf_tex_wrap_s));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_tex_wrap_t",                   jitSymbolAddress(&aiml_gltf_tex_wrap_t));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_tex_min_filter",               jitSymbolAddress(&aiml_gltf_tex_min_filter));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_tex_mag_filter",               jitSymbolAddress(&aiml_gltf_tex_mag_filter));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_img_pixels_rgba",              jitSymbolAddress(&aiml_gltf_img_pixels_rgba));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_img_width",                    jitSymbolAddress(&aiml_gltf_img_width));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_img_height",                   jitSymbolAddress(&aiml_gltf_img_height));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_img_to_gl_texture",            jitSymbolAddress(&aiml_gltf_img_to_gl_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_name",                    jitSymbolAddress(&aiml_gltf_anim_name));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_duration",                jitSymbolAddress(&aiml_gltf_anim_duration));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_sample_translation_x",    jitSymbolAddress(&aiml_gltf_anim_sample_translation_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_sample_translation_y",    jitSymbolAddress(&aiml_gltf_anim_sample_translation_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_sample_translation_z",    jitSymbolAddress(&aiml_gltf_anim_sample_translation_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_sample_rotation_x",       jitSymbolAddress(&aiml_gltf_anim_sample_rotation_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_sample_rotation_y",       jitSymbolAddress(&aiml_gltf_anim_sample_rotation_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_sample_rotation_z",       jitSymbolAddress(&aiml_gltf_anim_sample_rotation_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_anim_sample_rotation_w",       jitSymbolAddress(&aiml_gltf_anim_sample_rotation_w));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_skin_joint_count",             jitSymbolAddress(&aiml_gltf_skin_joint_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_skin_inverse_bind_matrices",   jitSymbolAddress(&aiml_gltf_skin_inverse_bind_matrices));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_skin_joints_fill",             jitSymbolAddress(&aiml_gltf_skin_joints_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_img_to_gl_texture",            jitSymbolAddress(&aiml_gltf_img_to_gl_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_to_gl_mesh",              jitSymbolAddress(&aiml_gltf_prim_to_gl_mesh));
    // gl
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_init",                           jitSymbolAddress(&aiml_gl_init));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_viewport",                       jitSymbolAddress(&aiml_gl_viewport));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_clear",                          jitSymbolAddress(&aiml_gl_clear));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_clear_depth",                    jitSymbolAddress(&aiml_gl_clear_depth));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_clear_all",                      jitSymbolAddress(&aiml_gl_clear_all));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_enable_depth_test",              jitSymbolAddress(&aiml_gl_enable_depth_test));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_disable_depth_test",             jitSymbolAddress(&aiml_gl_disable_depth_test));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_enable_blend",                   jitSymbolAddress(&aiml_gl_enable_blend));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_disable_blend",                  jitSymbolAddress(&aiml_gl_disable_blend));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_enable_cull_face",               jitSymbolAddress(&aiml_gl_enable_cull_face));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_cull_back",                      jitSymbolAddress(&aiml_gl_cull_back));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_cull_front",                     jitSymbolAddress(&aiml_gl_cull_front));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_wireframe",                      jitSymbolAddress(&aiml_gl_wireframe));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_polygon_offset",                 jitSymbolAddress(&aiml_gl_polygon_offset));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_enable_polygon_offset_fill",     jitSymbolAddress(&aiml_gl_enable_polygon_offset_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_disable_polygon_offset_fill",    jitSymbolAddress(&aiml_gl_disable_polygon_offset_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_create_buffer",                  jitSymbolAddress(&aiml_gl_create_buffer));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_create_buffer_dynamic",          jitSymbolAddress(&aiml_gl_create_buffer_dynamic));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_create_index_buffer",            jitSymbolAddress(&aiml_gl_create_index_buffer));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_buffer_reserve_bytes", jitSymbolAddress(&aiml_gl_buffer_reserve_bytes));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_buffer_update_range", jitSymbolAddress(&aiml_gl_buffer_update_range));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_vao_attrib_divisor", jitSymbolAddress(&aiml_gl_vao_attrib_divisor));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_draw_elements_instanced", jitSymbolAddress(&aiml_gl_draw_elements_instanced));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_buffer_update",                  jitSymbolAddress(&aiml_gl_buffer_update));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_buffer_delete",                  jitSymbolAddress(&aiml_gl_buffer_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_create_vao",                     jitSymbolAddress(&aiml_gl_create_vao));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_vao_bind_vbo",                   jitSymbolAddress(&aiml_gl_vao_bind_vbo));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_vao_bind_ibo",                   jitSymbolAddress(&aiml_gl_vao_bind_ibo));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_vao_attrib",                     jitSymbolAddress(&aiml_gl_vao_attrib));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_vao_attrib_i",                   jitSymbolAddress(&aiml_gl_vao_attrib_i));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_vao_delete",                     jitSymbolAddress(&aiml_gl_vao_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_compile_shader",                 jitSymbolAddress(&aiml_gl_compile_shader));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_load_shader",                    jitSymbolAddress(&aiml_gl_load_shader));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_failed",                  jitSymbolAddress(&aiml_gl_shader_failed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_error",                   jitSymbolAddress(&aiml_gl_shader_error));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_use",                     jitSymbolAddress(&aiml_gl_shader_use));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_uniform_f32",             jitSymbolAddress(&aiml_gl_shader_uniform_f32));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_uniform_i32",             jitSymbolAddress(&aiml_gl_shader_uniform_i32));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_uniform_vec2",            jitSymbolAddress(&aiml_gl_shader_uniform_vec2));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_uniform_vec3",            jitSymbolAddress(&aiml_gl_shader_uniform_vec3));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_uniform_vec4",            jitSymbolAddress(&aiml_gl_shader_uniform_vec4));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_uniform_mat4",            jitSymbolAddress(&aiml_gl_shader_uniform_mat4));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_uniform_mat4_array",      jitSymbolAddress(&aiml_gl_shader_uniform_mat4_array));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_shader_delete",                  jitSymbolAddress(&aiml_gl_shader_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_load_texture",                   jitSymbolAddress(&aiml_gl_load_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_create_texture",                 jitSymbolAddress(&aiml_gl_create_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_texture_set_wrap",               jitSymbolAddress(&aiml_gl_texture_set_wrap));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_texture_set_filter",             jitSymbolAddress(&aiml_gl_texture_set_filter));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_texture_gen_mipmaps",            jitSymbolAddress(&aiml_gl_texture_gen_mipmaps));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_texture_delete",                 jitSymbolAddress(&aiml_gl_texture_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_bind_texture",                   jitSymbolAddress(&aiml_gl_bind_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_draw_arrays",                    jitSymbolAddress(&aiml_gl_draw_arrays));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_draw_elements",                  jitSymbolAddress(&aiml_gl_draw_elements));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_draw_lines",                     jitSymbolAddress(&aiml_gl_draw_lines));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_draw_arrays_mode",               jitSymbolAddress(&aiml_gl_draw_arrays_mode));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_create_framebuffer",             jitSymbolAddress(&aiml_gl_create_framebuffer));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_bind_framebuffer",               jitSymbolAddress(&aiml_gl_bind_framebuffer));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_bind_default_framebuffer",       jitSymbolAddress(&aiml_gl_bind_default_framebuffer));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_framebuffer_color_texture",      jitSymbolAddress(&aiml_gl_framebuffer_color_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_framebuffer_resize",             jitSymbolAddress(&aiml_gl_framebuffer_resize));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_framebuffer_delete",             jitSymbolAddress(&aiml_gl_framebuffer_delete));
    // gl_mesh
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_create_mesh",                    jitSymbolAddress(&aiml_gl_create_mesh));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_mesh_draw",                      jitSymbolAddress(&aiml_gl_mesh_draw));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_mesh_draw_count",                jitSymbolAddress(&aiml_gl_mesh_draw_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_mesh_index_count",               jitSymbolAddress(&aiml_gl_mesh_index_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_mesh_delete",                    jitSymbolAddress(&aiml_gl_mesh_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gl_mesh_set_attribute",             jitSymbolAddress(&aiml_gl_mesh_set_attribute));
    // gltf prim.to_gl_mesh
    llvm::sys::DynamicLibrary::AddSymbol("aiml_gltf_prim_to_gl_mesh",              jitSymbolAddress(&aiml_gltf_prim_to_gl_mesh));
    // engine namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_create_window",              jitSymbolAddress(&aiml_engine_create_window));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_create_window_fullscreen",   jitSymbolAddress(&aiml_engine_create_window_fullscreen));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_destroy_window",             jitSymbolAddress(&aiml_engine_destroy_window));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_set_title",                  jitSymbolAddress(&aiml_engine_set_title));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_maximize_window",            jitSymbolAddress(&aiml_engine_maximize_window));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_window_size_x",              jitSymbolAddress(&aiml_engine_window_size_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_window_size_y",              jitSymbolAddress(&aiml_engine_window_size_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_make_current",               jitSymbolAddress(&aiml_engine_make_current));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_set_vsync",                  jitSymbolAddress(&aiml_engine_set_vsync));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_run",                        jitSymbolAddress(&aiml_engine_run));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_running",                    jitSymbolAddress(&aiml_engine_running));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_swap",                       jitSymbolAddress(&aiml_engine_swap));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_quit",                       jitSymbolAddress(&aiml_engine_quit));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_dt",                         jitSymbolAddress(&aiml_engine_dt));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_time",                       jitSymbolAddress(&aiml_engine_time));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_fps",                        jitSymbolAddress(&aiml_engine_fps));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_frame",                      jitSymbolAddress(&aiml_engine_frame));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_target_fps",                 jitSymbolAddress(&aiml_engine_target_fps));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_platform",                   jitSymbolAddress(&aiml_engine_platform));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_screen_size_x",              jitSymbolAddress(&aiml_engine_screen_size_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_screen_size_y",              jitSymbolAddress(&aiml_engine_screen_size_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_dpi",                        jitSymbolAddress(&aiml_engine_dpi));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_is_mobile",                  jitSymbolAddress(&aiml_engine_is_mobile));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_is_web",                     jitSymbolAddress(&aiml_engine_is_web));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_glfw_window",                jitSymbolAddress(&aiml_engine_glfw_window));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_register_input_update",      jitSymbolAddress(&aiml_engine_register_input_update));
    // prefab namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_scene_init",                 jitSymbolAddress(&aiml_prefab_scene_init));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_register",                   jitSymbolAddress(&aiml_prefab_register));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_instantiate",                jitSymbolAddress(&aiml_prefab_instantiate));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_destroy",                    jitSymbolAddress(&aiml_prefab_destroy));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_pos",                    jitSymbolAddress(&aiml_prefab_set_pos));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_pos_rel",                jitSymbolAddress(&aiml_prefab_set_pos_rel));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_x",                      jitSymbolAddress(&aiml_prefab_get_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_y",                      jitSymbolAddress(&aiml_prefab_get_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_scale",                  jitSymbolAddress(&aiml_prefab_set_scale));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_scale",                  jitSymbolAddress(&aiml_prefab_get_scale));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_rotation",               jitSymbolAddress(&aiml_prefab_set_rotation));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_rotation",               jitSymbolAddress(&aiml_prefab_get_rotation));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_z",                      jitSymbolAddress(&aiml_prefab_set_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_z",                      jitSymbolAddress(&aiml_prefab_get_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_visible",                jitSymbolAddress(&aiml_prefab_set_visible));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_visible",                jitSymbolAddress(&aiml_prefab_get_visible));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_alpha",                  jitSymbolAddress(&aiml_prefab_set_alpha));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_alpha",                  jitSymbolAddress(&aiml_prefab_get_alpha));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_draggable",              jitSymbolAddress(&aiml_prefab_set_draggable));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_layout_hflow",               jitSymbolAddress(&aiml_engine_layout_hflow));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_layout_vflow",               jitSymbolAddress(&aiml_engine_layout_vflow));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_engine_layout_stack",               jitSymbolAddress(&aiml_engine_layout_stack));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_width",                  jitSymbolAddress(&aiml_prefab_get_width));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_height",                 jitSymbolAddress(&aiml_prefab_get_height));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_text",                   jitSymbolAddress(&aiml_prefab_set_text));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_texture",                jitSymbolAddress(&aiml_prefab_set_texture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_texture_lease",          jitSymbolAddress(&aiml_prefab_set_texture_lease));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_color",                  jitSymbolAddress(&aiml_prefab_set_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_bg_color",               jitSymbolAddress(&aiml_prefab_set_bg_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_border_color",           jitSymbolAddress(&aiml_prefab_set_border_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_child_visible",          jitSymbolAddress(&aiml_prefab_set_child_visible));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_container_set_compact",      jitSymbolAddress(&aiml_prefab_container_set_compact));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_tree_row",                   jitSymbolAddress(&aiml_prefab_tree_row));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_tree_open",                  jitSymbolAddress(&aiml_prefab_tree_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_tree_open",              jitSymbolAddress(&aiml_prefab_set_tree_open));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_tree_toggled",               jitSymbolAddress(&aiml_prefab_tree_toggled));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_note_thrown_message",               jitSymbolAddress(&aiml_note_thrown_message));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_child",                      jitSymbolAddress(&aiml_prefab_child));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_dock_x",                     jitSymbolAddress(&aiml_prefab_dock_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_dock_y",                     jitSymbolAddress(&aiml_prefab_dock_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_grid_cell_rect",                 jitSymbolAddress(&aiml_ui_grid_cell_rect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_draw_scene",                 jitSymbolAddress(&aiml_prefab_draw_scene));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_hit_test",                   jitSymbolAddress(&aiml_prefab_hit_test));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_update_hover",               jitSymbolAddress(&aiml_prefab_update_hover));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_hovered",                jitSymbolAddress(&aiml_prefab_get_hovered));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_is_hovered",                 jitSymbolAddress(&aiml_prefab_is_hovered));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_was_clicked",                jitSymbolAddress(&aiml_prefab_was_clicked));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_update_drag",                jitSymbolAddress(&aiml_prefab_update_drag));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_dragged",                jitSymbolAddress(&aiml_prefab_get_dragged));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_cancel_drag",                jitSymbolAddress(&aiml_prefab_cancel_drag));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_add_child",                  jitSymbolAddress(&aiml_prefab_add_child));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_remove_child",               jitSymbolAddress(&aiml_prefab_remove_child));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_clip",                   jitSymbolAddress(&aiml_prefab_set_clip));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_scroll",                 jitSymbolAddress(&aiml_prefab_set_scroll));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_focus",                  jitSymbolAddress(&aiml_prefab_set_focus));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_scroll_to_end",              jitSymbolAddress(&aiml_prefab_scroll_to_end));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_scroll_x",               jitSymbolAddress(&aiml_prefab_get_scroll_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_scroll_y",               jitSymbolAddress(&aiml_prefab_get_scroll_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_bar_value",              jitSymbolAddress(&aiml_prefab_set_bar_value));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_bar_max",                jitSymbolAddress(&aiml_prefab_set_bar_max));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_bar_fill",               jitSymbolAddress(&aiml_prefab_set_bar_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_get_slider_value",           jitSymbolAddress(&aiml_prefab_get_slider_value));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_slider_value",           jitSymbolAddress(&aiml_prefab_set_slider_value));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_slider_min",             jitSymbolAddress(&aiml_prefab_set_slider_min));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_slider_max",             jitSymbolAddress(&aiml_prefab_set_slider_max));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_connect",                    jitSymbolAddress(&aiml_prefab_connect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_connector_set_colors",              jitSymbolAddress(&aiml_connector_set_colors));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_connector_set_highlight",           jitSymbolAddress(&aiml_connector_set_highlight));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_connector_set_width",               jitSymbolAddress(&aiml_connector_set_width));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_connector_set_bow",                 jitSymbolAddress(&aiml_connector_set_bow));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_connector_set_visible",             jitSymbolAddress(&aiml_connector_set_visible));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_connector_set_z",                   jitSymbolAddress(&aiml_connector_set_z));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_connector_set_port",                jitSymbolAddress(&aiml_connector_set_port));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_connector_destroy",                 jitSymbolAddress(&aiml_connector_destroy));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_connector_anchor",       jitSymbolAddress(&aiml_prefab_set_connector_anchor));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_font",                   jitSymbolAddress(&aiml_prefab_set_font));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_register_callback",          jitSymbolAddress(&aiml_prefab_register_callback));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_material_register",                 jitSymbolAddress(&aiml_material_register));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_material_register",                 jitSymbolAddress(&aiml_material_register));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_text_value",                 jitSymbolAddress(&aiml_prefab_text_value));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_child_clicked",              jitSymbolAddress(&aiml_prefab_child_clicked));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_child_focused",              jitSymbolAddress(&aiml_prefab_child_focused));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_child_checked",              jitSymbolAddress(&aiml_prefab_child_checked));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_prefab_set_checked",                jitSymbolAddress(&aiml_prefab_set_checked));
    // storage namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_storage_get",                       jitSymbolAddress(&aiml_storage_get));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_storage_set",                       jitSymbolAddress(&aiml_storage_set));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_storage_delete",                    jitSymbolAddress(&aiml_storage_delete));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_storage_has",                       jitSymbolAddress(&aiml_storage_has));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_storage_clear",                     jitSymbolAddress(&aiml_storage_clear));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_storage_host",                      jitSymbolAddress(&aiml_storage_host));
    // input namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_type",                  jitSymbolAddress(&aiml_input_event_type));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_key",                   jitSymbolAddress(&aiml_input_event_key));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_btn",                   jitSymbolAddress(&aiml_input_event_btn));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_pos_x",                 jitSymbolAddress(&aiml_input_event_pos_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_pos_y",                 jitSymbolAddress(&aiml_input_event_pos_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_scroll_x",              jitSymbolAddress(&aiml_input_event_scroll_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_scroll_y",              jitSymbolAddress(&aiml_input_event_scroll_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_char_",                 jitSymbolAddress(&aiml_input_event_char_));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_init",                        jitSymbolAddress(&aiml_input_init));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_update",                      jitSymbolAddress(&aiml_input_update));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_set_capture",                 jitSymbolAddress(&aiml_input_set_capture));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_key_down",                    jitSymbolAddress(&aiml_input_key_down));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_key_pressed",                 jitSymbolAddress(&aiml_input_key_pressed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_key_released",                jitSymbolAddress(&aiml_input_key_released));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_pos_x",                 jitSymbolAddress(&aiml_input_mouse_pos_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_pos_y",                 jitSymbolAddress(&aiml_input_mouse_pos_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_delta_x",               jitSymbolAddress(&aiml_input_mouse_delta_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_delta_y",               jitSymbolAddress(&aiml_input_mouse_delta_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_button",                jitSymbolAddress(&aiml_input_mouse_button));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_pressed",               jitSymbolAddress(&aiml_input_mouse_pressed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_released",              jitSymbolAddress(&aiml_input_mouse_released));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_scroll_x",              jitSymbolAddress(&aiml_input_mouse_scroll_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_mouse_scroll_y",              jitSymbolAddress(&aiml_input_mouse_scroll_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_gamepad_connected",           jitSymbolAddress(&aiml_input_gamepad_connected));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_gamepad_axis",                jitSymbolAddress(&aiml_input_gamepad_axis));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_gamepad_button",              jitSymbolAddress(&aiml_input_gamepad_button));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_gamepad_pressed",             jitSymbolAddress(&aiml_input_gamepad_pressed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_has_event",                   jitSymbolAddress(&aiml_input_has_event));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_next_event",                  jitSymbolAddress(&aiml_input_next_event));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_clear_events",                jitSymbolAddress(&aiml_input_clear_events));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_map_axis",                    jitSymbolAddress(&aiml_input_map_axis));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_map_axis_mouse",              jitSymbolAddress(&aiml_input_map_axis_mouse));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_map_axis_gamepad",            jitSymbolAddress(&aiml_input_map_axis_gamepad));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_map_action",                  jitSymbolAddress(&aiml_input_map_action));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_map_action_mouse",            jitSymbolAddress(&aiml_input_map_action_mouse));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_map_action_gamepad",          jitSymbolAddress(&aiml_input_map_action_gamepad));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_unmap",                       jitSymbolAddress(&aiml_input_unmap));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_clear_mappings",              jitSymbolAddress(&aiml_input_clear_mappings));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_axis",                        jitSymbolAddress(&aiml_input_axis));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_action_down",                 jitSymbolAddress(&aiml_input_action_down));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_action_pressed",              jitSymbolAddress(&aiml_input_action_pressed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_action_released",             jitSymbolAddress(&aiml_input_action_released));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_delta_x",              jitSymbolAddress(&aiml_input_event_delta_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_event_delta_y",              jitSymbolAddress(&aiml_input_event_delta_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_active",                jitSymbolAddress(&aiml_input_drag_active));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_started",               jitSymbolAddress(&aiml_input_drag_started));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_ended",                 jitSymbolAddress(&aiml_input_drag_ended));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_origin_x",              jitSymbolAddress(&aiml_input_drag_origin_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_origin_y",              jitSymbolAddress(&aiml_input_drag_origin_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_delta_x",               jitSymbolAddress(&aiml_input_drag_delta_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_delta_y",               jitSymbolAddress(&aiml_input_drag_delta_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_set_payload",           jitSymbolAddress(&aiml_input_drag_set_payload));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_get_payload",           jitSymbolAddress(&aiml_input_drag_get_payload));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_input_drag_set_threshold",         jitSymbolAddress(&aiml_input_drag_set_threshold));
    // audio namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_init",                              jitSymbolAddress(&aiml_audio_init));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_shutdown",                          jitSymbolAddress(&aiml_audio_shutdown));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_set_volume",                        jitSymbolAddress(&aiml_audio_set_volume));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_load",                              jitSymbolAddress(&aiml_audio_load));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_load_stream",                       jitSymbolAddress(&aiml_audio_load_stream));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_create_group",                      jitSymbolAddress(&aiml_audio_create_group));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_play",                        jitSymbolAddress(&aiml_audio_sound_play));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_pause",                       jitSymbolAddress(&aiml_audio_sound_pause));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_stop",                        jitSymbolAddress(&aiml_audio_sound_stop));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_loop",                    jitSymbolAddress(&aiml_audio_sound_set_loop));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_volume",                  jitSymbolAddress(&aiml_audio_sound_set_volume));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_pitch",                   jitSymbolAddress(&aiml_audio_sound_set_pitch));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_pan",                     jitSymbolAddress(&aiml_audio_sound_set_pan));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_seek",                        jitSymbolAddress(&aiml_audio_sound_seek));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_free",                        jitSymbolAddress(&aiml_audio_sound_free));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_is_playing",                  jitSymbolAddress(&aiml_audio_sound_is_playing));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_is_finished",                 jitSymbolAddress(&aiml_audio_sound_is_finished));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_duration",                    jitSymbolAddress(&aiml_audio_sound_duration));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_position",                    jitSymbolAddress(&aiml_audio_sound_position));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_group",                   jitSymbolAddress(&aiml_audio_sound_set_group));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_position",                jitSymbolAddress(&aiml_audio_sound_set_position));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_velocity",                jitSymbolAddress(&aiml_audio_sound_set_velocity));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_attenuation",             jitSymbolAddress(&aiml_audio_sound_set_attenuation));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_spatialization",          jitSymbolAddress(&aiml_audio_sound_set_spatialization));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_sound_set_directional_attenuation", jitSymbolAddress(&aiml_audio_sound_set_directional_attenuation));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_group_set_volume",                  jitSymbolAddress(&aiml_audio_group_set_volume));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_group_pause_all",                   jitSymbolAddress(&aiml_audio_group_pause_all));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_group_resume_all",                  jitSymbolAddress(&aiml_audio_group_resume_all));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_group_stop_all",                    jitSymbolAddress(&aiml_audio_group_stop_all));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_set_listener",                      jitSymbolAddress(&aiml_audio_set_listener));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_audio_set_listener_velocity",             jitSymbolAddress(&aiml_audio_set_listener_velocity));
    // mirror namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_listen",                     jitSymbolAddress(&aiml_mirror_listen));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_listen_max",                 jitSymbolAddress(&aiml_mirror_listen_max));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_connect",                    jitSymbolAddress(&aiml_mirror_connect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_connect_timeout",            jitSymbolAddress(&aiml_mirror_connect_timeout));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_close",              jitSymbolAddress(&aiml_mirror_session_close));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_update",             jitSymbolAddress(&aiml_mirror_session_update));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_is_connected",       jitSymbolAddress(&aiml_mirror_session_is_connected));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_peer_count",         jitSymbolAddress(&aiml_mirror_session_peer_count));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_snapshot_revision",  jitSymbolAddress(&aiml_mirror_session_snapshot_revision));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_snapshot_error",     jitSymbolAddress(&aiml_mirror_session_snapshot_error));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_register",            jitSymbolAddress(&aiml_mirror_session_register));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_register_id",         jitSymbolAddress(&aiml_mirror_session_register_id));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_register_typed",      jitSymbolAddress(&aiml_mirror_session_register_typed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_register_id_typed",   jitSymbolAddress(&aiml_mirror_session_register_id_typed));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_unregister",         jitSymbolAddress(&aiml_mirror_session_unregister));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_has_event",          jitSymbolAddress(&aiml_mirror_session_has_event));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_next_event",         jitSymbolAddress(&aiml_mirror_session_next_event));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_set_sync_rate",      jitSymbolAddress(&aiml_mirror_session_set_sync_rate));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_sync_now",           jitSymbolAddress(&aiml_mirror_session_sync_now));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_set_sync_mode",      jitSymbolAddress(&aiml_mirror_session_set_sync_mode));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_set_rpc_target",     jitSymbolAddress(&aiml_mirror_session_set_rpc_target));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_event_type",                 jitSymbolAddress(&aiml_mirror_event_type));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_type_enum",                  jitSymbolAddress(&aiml_mirror_type_enum));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_event_peer",                 jitSymbolAddress(&aiml_mirror_event_peer));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_event_net_id",               jitSymbolAddress(&aiml_mirror_event_net_id));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_send_rpc",           jitSymbolAddress(&aiml_mirror_session_send_rpc));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_send_rpc_model",     jitSymbolAddress(&aiml_mirror_session_send_rpc_model));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_send_and_await",     jitSymbolAddress(&aiml_mirror_session_send_and_await));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_rpc_event_decode_into",             jitSymbolAddress(&aiml_rpc_event_decode_into));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_has_rpc",            jitSymbolAddress(&aiml_mirror_session_has_rpc));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_next_rpc",           jitSymbolAddress(&aiml_mirror_session_next_rpc));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_poll_event",         jitSymbolAddress(&aiml_mirror_session_poll_event));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_mirror_session_poll_rpc",           jitSymbolAddress(&aiml_mirror_session_poll_rpc));
    // ui namespace
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_init",                           jitSymbolAddress(&aiml_ui_init));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_begin",                          jitSymbolAddress(&aiml_ui_begin));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_end",                            jitSymbolAddress(&aiml_ui_end));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_begin_grid",                     jitSymbolAddress(&aiml_ui_begin_grid));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_end_grid",                       jitSymbolAddress(&aiml_ui_end_grid));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_set_gap",                        jitSymbolAddress(&aiml_ui_set_gap));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_begin_cell",                     jitSymbolAddress(&aiml_ui_begin_cell));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_end_cell",                       jitSymbolAddress(&aiml_ui_end_cell));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_set_align",                      jitSymbolAddress(&aiml_ui_set_align));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_set_scroll",                     jitSymbolAddress(&aiml_ui_set_scroll));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label",                          jitSymbolAddress(&aiml_ui_label));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_colored",                  jitSymbolAddress(&aiml_ui_label_colored));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_text_input",                     jitSymbolAddress(&aiml_ui_text_input));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_text_area",                      jitSymbolAddress(&aiml_ui_text_area));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button",                         jitSymbolAddress(&aiml_ui_button));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_icon",                    jitSymbolAddress(&aiml_ui_button_icon));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_checkbox",                       jitSymbolAddress(&aiml_ui_checkbox));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_spinbox",                        jitSymbolAddress(&aiml_ui_spinbox));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_toggle",                         jitSymbolAddress(&aiml_ui_toggle));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_radio",                          jitSymbolAddress(&aiml_ui_radio));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider",                         jitSymbolAddress(&aiml_ui_slider));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_int",                     jitSymbolAddress(&aiml_ui_slider_int));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_drag_f32",                       jitSymbolAddress(&aiml_ui_drag_f32));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_bar",                   jitSymbolAddress(&aiml_ui_progress_bar));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_bar_colored",           jitSymbolAddress(&aiml_ui_progress_bar_colored));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_image",                          jitSymbolAddress(&aiml_ui_image));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_image_sized",                    jitSymbolAddress(&aiml_ui_image_sized));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_rect",                           jitSymbolAddress(&aiml_ui_rect));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_rect_rounded",                   jitSymbolAddress(&aiml_ui_rect_rounded));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_separator",                      jitSymbolAddress(&aiml_ui_separator));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_spacer",                         jitSymbolAddress(&aiml_ui_spacer));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_same_line",                      jitSymbolAddress(&aiml_ui_same_line));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_newline",                        jitSymbolAddress(&aiml_ui_newline));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_begin_notebook",                jitSymbolAddress(&aiml_ui_begin_notebook));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_notebook_tab",                  jitSymbolAddress(&aiml_ui_notebook_tab));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_end_notebook",                  jitSymbolAddress(&aiml_ui_end_notebook));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_notebook_remove_clicked",       jitSymbolAddress(&aiml_ui_notebook_remove_clicked));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_push_style",                     jitSymbolAddress(&aiml_ui_push_style));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_pop_style",                      jitSymbolAddress(&aiml_ui_pop_style));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_set_default_style",              jitSymbolAddress(&aiml_ui_set_default_style));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_copy_current_style",             jitSymbolAddress(&aiml_ui_copy_current_style));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_load_font",                      jitSymbolAddress(&aiml_ui_load_font));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_load_font_default",              jitSymbolAddress(&aiml_ui_load_font_default));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_set_default_font",               jitSymbolAddress(&aiml_ui_set_default_font));
    // Widget style preset factories
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_new",               jitSymbolAddress(&aiml_ui_slider_style_new));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_new",               jitSymbolAddress(&aiml_ui_button_style_new));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_new",                jitSymbolAddress(&aiml_ui_label_style_new));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_new",             jitSymbolAddress(&aiml_ui_progress_style_new));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_new",                jitSymbolAddress(&aiml_ui_panel_style_new));
    // Slider style setters
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_thumb",         jitSymbolAddress(&aiml_ui_slider_style_set_thumb));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_track",         jitSymbolAddress(&aiml_ui_slider_style_set_track));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_color",         jitSymbolAddress(&aiml_ui_slider_style_set_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_bg_color",      jitSymbolAddress(&aiml_ui_slider_style_set_bg_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_hover_color",   jitSymbolAddress(&aiml_ui_slider_style_set_hover_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_active_color",  jitSymbolAddress(&aiml_ui_slider_style_set_active_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_border_color",  jitSymbolAddress(&aiml_ui_slider_style_set_border_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_corner_radius", jitSymbolAddress(&aiml_ui_slider_style_set_corner_radius));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_border_width",  jitSymbolAddress(&aiml_ui_slider_style_set_border_width));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_font",          jitSymbolAddress(&aiml_ui_slider_style_set_font));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_padding_x",     jitSymbolAddress(&aiml_ui_slider_style_set_padding_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_padding_y",     jitSymbolAddress(&aiml_ui_slider_style_set_padding_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_size_w",        jitSymbolAddress(&aiml_ui_slider_style_set_size_w));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_slider_style_set_size_h",        jitSymbolAddress(&aiml_ui_slider_style_set_size_h));
    // Button style setters
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_bg",            jitSymbolAddress(&aiml_ui_button_style_set_bg));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_hover",         jitSymbolAddress(&aiml_ui_button_style_set_hover));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_active",        jitSymbolAddress(&aiml_ui_button_style_set_active));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_color",         jitSymbolAddress(&aiml_ui_button_style_set_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_bg_color",      jitSymbolAddress(&aiml_ui_button_style_set_bg_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_hover_color",   jitSymbolAddress(&aiml_ui_button_style_set_hover_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_active_color",  jitSymbolAddress(&aiml_ui_button_style_set_active_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_border_color",  jitSymbolAddress(&aiml_ui_button_style_set_border_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_corner_radius", jitSymbolAddress(&aiml_ui_button_style_set_corner_radius));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_border_width",  jitSymbolAddress(&aiml_ui_button_style_set_border_width));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_font",          jitSymbolAddress(&aiml_ui_button_style_set_font));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_padding_x",     jitSymbolAddress(&aiml_ui_button_style_set_padding_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_padding_y",     jitSymbolAddress(&aiml_ui_button_style_set_padding_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_size_w",        jitSymbolAddress(&aiml_ui_button_style_set_size_w));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_button_style_set_size_h",        jitSymbolAddress(&aiml_ui_button_style_set_size_h));
    // Label style setters
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_color",          jitSymbolAddress(&aiml_ui_label_style_set_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_bg_color",       jitSymbolAddress(&aiml_ui_label_style_set_bg_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_hover_color",    jitSymbolAddress(&aiml_ui_label_style_set_hover_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_active_color",   jitSymbolAddress(&aiml_ui_label_style_set_active_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_border_color",   jitSymbolAddress(&aiml_ui_label_style_set_border_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_corner_radius",  jitSymbolAddress(&aiml_ui_label_style_set_corner_radius));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_border_width",   jitSymbolAddress(&aiml_ui_label_style_set_border_width));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_font",           jitSymbolAddress(&aiml_ui_label_style_set_font));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_padding_x",      jitSymbolAddress(&aiml_ui_label_style_set_padding_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_padding_y",      jitSymbolAddress(&aiml_ui_label_style_set_padding_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_size_w",         jitSymbolAddress(&aiml_ui_label_style_set_size_w));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_label_style_set_size_h",         jitSymbolAddress(&aiml_ui_label_style_set_size_h));
    // Progress style setters
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_fill",        jitSymbolAddress(&aiml_ui_progress_style_set_fill));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_bg_tex",      jitSymbolAddress(&aiml_ui_progress_style_set_bg_tex));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_color",       jitSymbolAddress(&aiml_ui_progress_style_set_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_bg_color",    jitSymbolAddress(&aiml_ui_progress_style_set_bg_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_hover_color", jitSymbolAddress(&aiml_ui_progress_style_set_hover_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_active_color",jitSymbolAddress(&aiml_ui_progress_style_set_active_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_border_color",jitSymbolAddress(&aiml_ui_progress_style_set_border_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_corner_radius",jitSymbolAddress(&aiml_ui_progress_style_set_corner_radius));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_border_width",jitSymbolAddress(&aiml_ui_progress_style_set_border_width));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_font",        jitSymbolAddress(&aiml_ui_progress_style_set_font));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_padding_x",   jitSymbolAddress(&aiml_ui_progress_style_set_padding_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_padding_y",   jitSymbolAddress(&aiml_ui_progress_style_set_padding_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_size_w",      jitSymbolAddress(&aiml_ui_progress_style_set_size_w));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_progress_style_set_size_h",      jitSymbolAddress(&aiml_ui_progress_style_set_size_h));
    // Panel style setters
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_bg_tex",         jitSymbolAddress(&aiml_ui_panel_style_set_bg_tex));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_color",          jitSymbolAddress(&aiml_ui_panel_style_set_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_bg_color",       jitSymbolAddress(&aiml_ui_panel_style_set_bg_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_hover_color",    jitSymbolAddress(&aiml_ui_panel_style_set_hover_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_active_color",   jitSymbolAddress(&aiml_ui_panel_style_set_active_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_border_color",   jitSymbolAddress(&aiml_ui_panel_style_set_border_color));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_corner_radius",  jitSymbolAddress(&aiml_ui_panel_style_set_corner_radius));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_border_width",   jitSymbolAddress(&aiml_ui_panel_style_set_border_width));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_font",           jitSymbolAddress(&aiml_ui_panel_style_set_font));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_padding_x",      jitSymbolAddress(&aiml_ui_panel_style_set_padding_x));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_padding_y",      jitSymbolAddress(&aiml_ui_panel_style_set_padding_y));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_size_w",         jitSymbolAddress(&aiml_ui_panel_style_set_size_w));
    llvm::sys::DynamicLibrary::AddSymbol("aiml_ui_panel_style_set_size_h",         jitSymbolAddress(&aiml_ui_panel_style_set_size_h));
    // libm scalar functions (resolved from libc.so at runtime, but AddSymbol ensures JIT finds them)
    llvm::sys::DynamicLibrary::AddSymbol("sinf",   jitSymbolAddress(&sinf));
    llvm::sys::DynamicLibrary::AddSymbol("cosf",   jitSymbolAddress(&cosf));
    llvm::sys::DynamicLibrary::AddSymbol("tanf",   jitSymbolAddress(&tanf));
    llvm::sys::DynamicLibrary::AddSymbol("asinf",  jitSymbolAddress(&asinf));
    llvm::sys::DynamicLibrary::AddSymbol("acosf",  jitSymbolAddress(&acosf));
    llvm::sys::DynamicLibrary::AddSymbol("sqrtf",  jitSymbolAddress(&sqrtf));
    llvm::sys::DynamicLibrary::AddSymbol("logf",   jitSymbolAddress(&logf));
    llvm::sys::DynamicLibrary::AddSymbol("log2f",  jitSymbolAddress(&log2f));
    llvm::sys::DynamicLibrary::AddSymbol("floorf", jitSymbolAddress(&floorf));
    llvm::sys::DynamicLibrary::AddSymbol("ceilf",  jitSymbolAddress(&ceilf));
    llvm::sys::DynamicLibrary::AddSymbol("roundf", jitSymbolAddress(&roundf));
    llvm::sys::DynamicLibrary::AddSymbol("fabsf",  jitSymbolAddress(&fabsf));
    llvm::sys::DynamicLibrary::AddSymbol("atan2f", jitSymbolAddress(&atan2f));
    llvm::sys::DynamicLibrary::AddSymbol("powf",   jitSymbolAddress(&powf));
    llvm::sys::DynamicLibrary::AddSymbol("fmodf",  jitSymbolAddress(&fmodf));

    std::string errStr;
    if (!module_) {
        LOG_ERROR("Module is empty. Did you compile first?");
        return 1;
    }

    // Verify IR before JIT execution — invalid IR causes hard crashes inside LLVM.
    {
        bool anyFail = false;
        for (auto& F : *module_) {
            std::string msg;
            llvm::raw_string_ostream s(msg);
            if (llvm::verifyFunction(F, &s)) {
                LOG_ERROR("Function '" + F.getName().str() + "' verification FAILED: " + msg);
                anyFail = true;
            }
        }
        std::string msg;
        llvm::raw_string_ostream s(msg);
        if (llvm::verifyModule(*module_, &s)) {
            LOG_ERROR("Module verification FAILED before JIT: " + msg);
            anyFail = true;
        }
        if (anyFail) {
            std::error_code ec;
            llvm::raw_fd_ostream irDump("/tmp/aiml_bad_module.ll", ec, llvm::sys::fs::OF_None);
            if (!ec) { module_->print(irDump, nullptr); }
            LOG_ERROR("IR dumped to /tmp/aiml_bad_module.ll");
            return 1;
        }
    }

    // Set Target Triple
    module_->setTargetTriple(aiml_llvm::triple(llvm::sys::getDefaultTargetTriple()));

    if (optimizeLevel > 0) {   // spec/70 §12
        const std::unique_ptr<llvm::TargetMachine> tm =
            outputTargetMachine(llvm::sys::getDefaultTargetTriple(), optimizeLevel);
        if (!tm) { return 1; }
        optimizeForOutput(tm.get());
    }

    LOG_DEBUG("Creating EngineBuilder...");
    llvm::EngineBuilder builder(std::move(module_));
    static_cast<void>(builder.setOptLevel(aiml::codeGenLevel(optimizeLevel)));
    static_cast<void>(builder.setErrorStr(&errStr));
    static_cast<void>(builder.setEngineKind(llvm::EngineKind::JIT));
    
    llvm::ExecutionEngine* engine = builder.create();
    if (engine == nullptr) {
        LOG_ERROR("Failed to create ExecutionEngine: " + errStr);
        return 1;
    }
    LOG_DEBUG("Engine created.");

    llvm::Function* const mainFunc = engine->FindFunctionNamed("main");
    if (mainFunc == nullptr) {
        LOG_ERROR("Function 'main' not found in module.");
        return 1;
    }

    // Load External Object Files (Imports) into Engine
    std::vector<std::unique_ptr<llvm::MemoryBuffer>> keptBuffers;
    for (const auto& objPath : linkedObjects) {
        auto bufferOrErr = llvm::MemoryBuffer::getFile(objPath);
        if (std::error_code EC = bufferOrErr.getError()) {
             LOG_ERROR("Failed to load object file for JIT: " + objPath + " -> " + EC.message());
        } else {
             std::unique_ptr<llvm::MemoryBuffer> buf = std::move(bufferOrErr.get());
             llvm::MemoryBufferRef bufRef = buf->getMemBufferRef();
             auto objOrErr = llvm::object::ObjectFile::createObjectFile(bufRef);
             
             if (!objOrErr) {
                 LOG_ERROR("Failed to create ObjectFile from buffer: " + objPath);
                 llvm::logAllUnhandledErrors(objOrErr.takeError(), llvm::errs(), "[JIT Error] ");
             } else {
                 engine->addObjectFile(std::move(objOrErr.get()));
                 keptBuffers.push_back(std::move(buf));
                 LOG_DEBUG("Loaded object file into Engine: " + objPath);
             }
        }
    }

    LOG_DEBUG("Found main. Running...");

    // Explicitly add printf
    // oculus-ignore OC-0167: JIT-compiled code binds the C library symbol itself, not a call
    llvm::sys::DynamicLibrary::AddSymbol("printf", jitSymbolAddress(&printf));
    // A thread of an isolated program belongs to that program, not to its host.
    llvm::sys::DynamicLibrary::AddSymbol("pthread_create", jitSymbolAddress(&aiml_jit_thread_create));

    LOG_DEBUG("Running main...");

    std::vector<llvm::GenericValue> args;
    args.push_back(llvm::GenericValue()); // argc
    args[0].IntVal = llvm::APInt(32, argc);
    args.push_back(llvm::GenericValue()); // argv
    args[1].PointerVal = argv;

    // Expose CompilerContext + engine to aiml_exec_code (called from JIT)
    aiml_set_active_context(compiler_ctx_, engine);
    // Link (relocate) before running: an unresolved or duplicate symbol makes RuntimeDyld zero the
    // whole relocation batch and main would jump to address 0. Report it instead.
    static_cast<void>(engine->getPointerToFunction(mainFunc));
    if (engine->hasError()) {
        aiml_set_active_context(nullptr, nullptr);
        LOG_ERROR("JIT link failed: " + engine->getErrorMessage());
        return 1;
    }
    // Top-level guard: an unhandled AIML exception (thrown deep in any function,
    // no matching catch) unwinds out of runFunction.  Catch it here so the
    // process reports the message and exits cleanly (code 2) instead of
    // std::terminate/core-dumping (spec/22 "Exception Propagation").
    compiling.unlock();   // the program itself runs outside the lock
    llvm::GenericValue result;
    try {
        result = engine->runFunction(mainFunc, args);
    } catch (...) {
        aiml_set_active_context(nullptr, nullptr);
        const char* const thrown = aiml_last_thrown_message();
        aiml::rt::err_print("Unhandled AIML exception: %s\n",
                     thrown != nullptr ? thrown : "(no message)");
        return 2;
    }
    aiml_set_active_context(nullptr, nullptr);

    LOG_DEBUG("Main finished. Result: " + std::to_string(result.IntVal.getSExtValue()));

    return result.IntVal.getSExtValue();
}

llvm::Function* AIMLCompiler::getPrintfPrototype(llvm::Module& module, llvm::IRBuilderBase& builder) {
    std::vector<llvm::Type*> printfArgs;
    printfArgs.push_back(builder.getInt8Ty()->getPointerTo()); // char* format
    llvm::FunctionType* const printfType = llvm::FunctionType::get(builder.getInt32Ty(), printfArgs, true); // true = varargs
    
    return llvm::Function::Create(printfType, llvm::Function::ExternalLinkage, "printf", module);
}

namespace fs = std::filesystem;

// ── JIT import cache (spec/37 §3) ────────────────────────────────────────────

namespace {
static std::string sha256Hex(llvm::StringRef data) {
    auto digest = llvm::SHA256::hash(llvm::arrayRefFromStringRef(data));
    return llvm::toHex(digest, /*LowerCase=*/true);
}

// Memoized by (path, size, mtime): computeImportCacheKey hashes every transitive
// file for every import, so re-reading unchanged files would dominate large graphs.
static std::string fileHash(const std::string& path) {
    struct Entry { uintmax_t sz; int64_t mt; std::string hash; };
    static std::unordered_map<std::string, Entry> cache;

    uintmax_t sz = 0;
    int64_t mt = 0;
    try {
        if (!fs::exists(path)) { return ""; }
        sz = fs::file_size(path);
        mt = fs::last_write_time(path).time_since_epoch().count();
    } catch (...) { return ""; }

    auto it = cache.find(path);
    if (it != cache.end() && it->second.sz == sz && it->second.mt == mt) {
        return it->second.hash;
    }

    std::ifstream in(path, std::ios::binary);
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string hash = sha256Hex(data);
    cache[path] = Entry{sz, mt, hash};
    return hash;
}

static std::string normalizePath(const std::string& p) {
    try {
        // weakly_canonical handles non-existing tail, absolute-izes the rest
        return fs::weakly_canonical(fs::path(p)).string();
    } catch (...) {
        return p;
    }
}

// Revision of an artefact as "<size>_<mtime>".  Empty if it cannot be determined.
static std::string artifactRev(const std::string& file) {
    if (file.empty() || !fs::exists(file)) { return ""; }
    try {
        std::stringstream ss;
        ss << fs::file_size(file) << "_"
           << fs::last_write_time(file).time_since_epoch().count();
        return ss.str();
    } catch (...) {
        return "";
    }
}

// spec/29_2 §12 (finding 2026-10-17): the cache key must name the revision of the
// COMPILER.  `compilerPath` only exists in a JIT run; in an
// AOT binary `g_active_context` is null, the path stays empty, and previously
// the key fell back to "unknown" — a shared bucket for ALL
// compiler versions, out of which stale code could come after a libaiml update.
//
// Second route instead of a placeholder: `dladdr` on a function of this
// translation unit yields the file that actually contains the compiler
// — in a JIT run the `aiml` binary, in an AOT binary `libaiml.so`.
// If that is unsuccessful too, the return value is EMPTY and the caller switches
// the cache off (fail closed) — a cache without a version key is worse
// than none.
static std::string compilerBinaryRev(const std::string& compilerPath) {
    static std::string cached;
    static bool haveCached = false;
    std::string ret_val{};
    if (haveCached) {
        ret_val = cached;
    } else {

        std::string rev = artifactRev(compilerPath);
        if (rev.empty()) {
            Dl_info info;
            if (dladdr(reinterpret_cast<void*>(&artifactRev), &info) != 0 && info.dli_fname != nullptr) {
                rev = artifactRev(info.dli_fname);
            }
        }
        if (rev.empty())
            LOG_WARNING("Object cache switched off: revision of the compiler cannot "
                        "be determined (spec/29_2 §12)");
        cached = rev;
        haveCached = true;
        ret_val = cached;
    }
    return ret_val;
}

// spec/68 F68-2: <venv>/__aiml_cache for an aiml in a venv, else $AIML_CACHE, else __aiml_cache.
static std::string cacheBaseDir() {
    return aiml::venv::aimlCacheDir();
}

// Removes other revisions' directories and own stale temp files not touched for an
// hour; a concurrently used second compiler binary keeps its directory.
static void sweepCache(const fs::path& base, const fs::path& own) {
    auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(1);
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(base, ec)) {
        std::string name = e.path().filename().string();
        if (e.path() == own || name.rfind("rev_", 0) != 0 || !e.is_directory(ec)) { continue; }
        if (fs::last_write_time(e.path(), ec) < cutoff) { fs::remove_all(e.path(), ec); }
    }
    for (const auto& e : fs::directory_iterator(own, ec)) {
        if (e.path().filename().string().find(".tmp.") == std::string::npos) { continue; }
        if (fs::last_write_time(e.path(), ec) < cutoff) { fs::remove(e.path(), ec); }
    }
}

static std::string cacheRevDir(const std::string& compilerPath) {
    static std::string dir;
    std::string ret_val{};
    if (!dir.empty()) {
        ret_val = dir;
    } else {
        fs::path base = cacheBaseDir();
        // Without a key nothing is ever READ (computeImportCacheKey returns "");
        // the directory then only serves as storage and is cleaned up by sweepCache.
        const std::string rev_tag = compilerBinaryRev(compilerPath);
        fs::path own = base / ("rev_" + (rev_tag.empty() ? std::string("nokey") : rev_tag));
        std::error_code ec;
        fs::create_directories(own, ec);
        fs::last_write_time(own, fs::file_time_type::clock::now(), ec);
        sweepCache(base, own);
        dir = own.string();
        ret_val = dir;
    }
    return ret_val;
}
}  // namespace

void AIMLCompiler::collectTransitiveImports(const std::string& path,
                                            std::set<std::string>& visited) const {
    std::string norm = normalizePath(path);
    if (visited.count(norm) != 0) { return; }       // cycle / dup guard
    visited.insert(norm);

    if (!fs::exists(norm)) { return; }
    try {
        YAML::Node root = YAML::LoadFile(norm);
        if (!root.IsSequence()) { return; }
        // Resolve relative imports against the importing file's directory.
        fs::path baseDir = fs::path(norm).parent_path();
        for (const auto& entry : root) {
            if (!entry.IsMap()) { continue; }
            if (entry["import"]) {
                std::string ip = entry["import"].as<std::string>();
                fs::path resolved = ip;
                if (!fs::exists(resolved)) {
                    // Walk up from importing file's directory.
                    fs::path cur = baseDir;
                    while (true) {
                        fs::path cand = cur / ip;
                        if (fs::exists(cand)) { resolved = cand; break; }
                        if (cur.empty() || cur == cur.root_path()) { break; }
                        cur = cur.parent_path();
                    }
                }
                collectTransitiveImports(resolved.string(), visited);
            }
        }
    } catch (...) {
        // Bad YAML in a transitive file: leave it in `visited` so its presence
        // (or absence) still affects the key, but don't recurse further.
    }
}

std::string AIMLCompiler::computeImportCacheKey(const std::string& sourcePath,
                                                bool libMode) const {
    std::stringstream keyText;
    keyText << "source=" << normalizePath(sourcePath) << "\n";
    keyText << "source_hash=" << fileHash(sourcePath) << "\n";

    // Transitive imports (sorted, normalized, hashed individually)
    std::set<std::string> transitive;
    collectTransitiveImports(sourcePath, transitive);
    transitive.erase(normalizePath(sourcePath));   // exclude self
    keyText << "transitive_count=" << transitive.size() << "\n";
    for (const auto& tp : transitive) {
        keyText << "  " << tp << "|" << fileHash(tp) << "\n";
    }

    keyText << "library_mode=" << (libMode ? 1 : 0) << "\n";
    // spec/72 F72-9: two variants never share an object.
    keyText << "defines=" << aiml::definesKey() << "\n";
    // spec/70 F70-103: nor do two optimization levels.
    keyText << "optimize=" << optimizeLevel << "\n";
    // spec/29_2 §12: no key without the compiler's revision — an empty
    // key makes checkCache() fail and thereby switches the cache off.
    const std::string comp_rev = compilerBinaryRev(compilerPath);
    if (comp_rev.empty()) { return ""; }
    keyText << "compiler_rev=" << comp_rev << "\n";

    return sha256Hex(keyText.str());
}

namespace {
static std::string keyedObjectPath(const std::string& cacheDir,
                                   const std::string& sourcePath,
                                   const std::string& cacheKey) {
    std::string sanitized;
    for (char c : sourcePath) {
        sanitized += (aiml::ascii_isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_');
    }
    return cacheDir + "/" + sanitized + "__" + cacheKey.substr(0, 32) + ".o";
}
}  // namespace

// Hit iff the keyed object exists: the file name carries the key (spec/37 §3).
bool AIMLCompiler::checkCache(const std::string& sourcePath,
                              bool libMode,
                              std::string& outCacheKey,
                              std::string& outObjPath) {
    if (!fs::exists(sourcePath)) {
        LOG_ERROR(sourcePath + ": Import source not found");
        return false;
    }
    outCacheKey = computeImportCacheKey(sourcePath, libMode);
    {   // spec/72 F72-8: a cached import still counts as a reader of the defines it names.
        std::ifstream rin(sourcePath);
        std::stringstream rtext;
        rtext << rin.rdbuf();
        aiml::definesNoteReader(rtext.str());
    }
    if (outCacheKey.empty()) { return false; }
    outObjPath = keyedObjectPath(cacheRevDir(compilerPath), sourcePath, outCacheKey);
    return fs::exists(outObjPath);
}

void AIMLCompiler::resolveImport(const std::string& path) {
    // Track imported source file for .d dependency output
    if (std::find(importedSourceFiles.begin(), importedSourceFiles.end(), path) == importedSourceFiles.end()) {
        importedSourceFiles.push_back(path);
    }

    // In object mode (noCache=true), the build tool (exodus) handles caching.
    // In JIT mode (noCache=false), use the internal semantic cache.
    std::string cacheKey;
    std::string objPath;

    if (!noCache) {
        if (checkCache(path, /*libMode=*/true, cacheKey, objPath)) {
            LOG_INFO("Cache HIT for import: " + path + " [" + cacheKey.substr(0,12) + "]");
            // Per-instance compiledKeys guard: avoid duplicate add to linkedObjects
            if (compiledKeys->insert(cacheKey).second) {
                linkedObjects.push_back(objPath);
            }
            return;
        }
        LOG_INFO("Cache MISS for import: " + path + " [" + cacheKey.substr(0,12) + "]. Compiling...");
    } else {
        LOG_INFO("Compiling import (no-cache): " + path);
    }

    // Output dir: use outputDir (build dir) when noCache, else the cache revision dir
    std::string outDir = (noCache && !outputDir.empty()) ? outputDir : cacheRevDir(compilerPath);
    if (!fs::exists(outDir)) { fs::create_directories(outDir); }

    // Object filename: keyed in JIT mode (collision-safe across contexts),
    // sanitized-only in noCache mode (exodus owns the namespace there).
    // Suffix: `.ll` when emitting text IR for an external toolchain (emcc),
    // `.o` otherwise. `aiml build` picks up the matching extension via
    // its expected-side-file logic.
    const char* const importExt = emitImportsAsLL ? ".ll" : ".o";
    if (noCache) {
        std::string sanitized;
        for (char c : path) {
            sanitized += (aiml::ascii_isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_');
        }
        objPath = outDir + "/" + sanitized + importExt;
    } else {
        objPath = keyedObjectPath(outDir, path, cacheKey);
    }

    // Per-instance guard: skip if this exact key was already compiled in
    // this run (e.g. diamond imports A→B, A→C, B→D, C→D).
    bool already_compiled = false;
    if (!noCache) { already_compiled = !compiledKeys->insert(cacheKey).second; }
    if (already_compiled) {
        linkedObjects.push_back(objPath);
        return;
    }

    // Create isolated compiler instance for the imported file; it sees only its
    // own import closure (spec/21 §2.1).
    AIMLCompiler subCompiler;
    subCompiler.compilerPath = this->compilerPath;
    subCompiler.libraryMode = true;
    subCompiler.noCache = this->noCache;
    subCompiler.outputDir = this->outputDir;
    subCompiler.compiledKeys = this->compiledKeys;   // share guard within run
    subCompiler.parsedPathsShared = this->parsedPathsShared;   // share parser dedup within run
    subCompiler.emitImportsAsLL = this->emitImportsAsLL;
    subCompiler.optimizeLevel = this->optimizeLevel;   // spec/70 F70-101
    subCompiler.reportPrefabsMode = this->reportPrefabsMode;
    if (!this->targetTripleStr.empty()) {
        subCompiler.setTargetTriple(this->targetTripleStr);
    }
    // Asset Registry (spec/44_7): propagate the same --asset-roots into the
    // sub-compiler so imported files' prefab/gl.tex literals validate against
    // the same store.  Without this the sub-compiler's scan("") would clear
    // the singleton and every literal lookup would fail.
    subCompiler.assetRootsStr = this->assetRootsStr;
    // Emit into a temp file and publish by rename only if the import (and its own
    // imports) compiled cleanly: a failed compile must never become a cache hit, and
    // concurrent runs only ever see complete objects (spec/37 §3).
    const int32_t errorsBefore = Logger::instance().threadErrorCount();
    subCompiler.compile(path, "/dev/null");
    if (!reportPrefabsMode && Logger::instance().threadErrorCount() == errorsBefore) {
        const std::string tmpPath = objPath + ".tmp." + std::to_string(getpid());
        if (emitImportsAsLL) {
            // Text IR for external toolchains (emcc). Library imports don't need
            // a main() entry point so we skip generateEntryPoint here.
            subCompiler.saveModule(tmpPath);
        } else {
            subCompiler.compileToObject(path, tmpPath);
        }
        std::error_code ec;
        if (Logger::instance().threadErrorCount() == errorsBefore) {
            fs::rename(tmpPath, objPath, ec);
            if (ec) LOG_ERROR("Could not publish " + objPath + ": " + ec.message());
        }
        fs::remove(tmpPath, ec);
    }

    // Linked objects, source files and the facts of the whole-program checks.
    mergeFacts(subCompiler);
    if (reportPrefabsMode) {
        allPrefabReport.insert(allPrefabReport.end(),
            subCompiler.allPrefabReport.begin(), subCompiler.allPrefabReport.end());
    }

    linkedObjects.push_back(objPath);
}

void AIMLCompiler::resolveImports(const std::vector<std::string>& paths) {
    // Without noCache the imports share a cache table of this process (compiledKeys), and
    // --prefab-report prints lines that are no facts: both stay in one process.
    if (importJobs <= 1 || paths.size() <= 1 || !noCache || reportPrefabsMode) {
        for (const std::string& path : paths) { resolveImport(path); }
        return;
    }
    // Biggest source first, so that no long one is left alone at the end.
    std::vector<uintmax_t> sizes;
    std::vector<size_t> order;
    for (const std::string& path : paths) {
        std::error_code ec;
        const uintmax_t size = fs::file_size(path, ec);
        order.push_back(order.size());
        sizes.push_back(ec ? 0 : size);
    }
    std::stable_sort(order.begin(), order.end(), [&sizes](size_t a, size_t b) { return sizes[a] > sizes[b]; });

    const std::vector<aiml::ForkResult> results = aiml::forkEach(order, importJobs, [&](size_t i) {
        aiml::renewCompileMutexInChild();
        // In the child: this compiler is a copy, emptied so that it reports this import only.
        static_cast<aiml::ImportFacts&>(*this) = aiml::ImportFacts{};
        importJobs = 1;
        const int32_t before = Logger::instance().threadErrorCount();
        resolveImport(paths[i]);
        return std::to_string(Logger::instance().threadErrorCount() - before) + "\n" + packFacts();
    });
    for (size_t i = 0; i < paths.size(); ++i) {
        const aiml::ForkResult& r = results[i];
        std::cout << r.out << std::flush;
        std::cerr << r.err << std::flush;
        aiml::ImportFacts facts;
        const size_t eol = r.data.find('\n');
        if (!r.failure.empty()) {
            LOG_ERROR(paths[i] + ": the import was not compiled: " + r.failure);
        } else if (eol == std::string::npos || !facts.unpackFacts(r.data.substr(eol + 1))) {
            LOG_ERROR(paths[i] + ": the import was not compiled: its result is incomplete");
        } else {
            Logger::instance().addErrors(std::stoi(r.data.substr(0, eol)));
            mergeFacts(facts);
        }
    }
}
