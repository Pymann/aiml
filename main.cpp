#include "src/sys/ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "src/sys/rt_libc.h"  // C library access goes through aiml::rt
#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <cstddef>
#include <cstdlib>
#include "compiler.h"
#include "src/core/asset_scanner.h"   // AssetScanner::all_stores() → write asset deps into the .d
#include "logger.h"
#include "src/core/venv.h"
#include "src/core/build.h"
#include "src/core/build_defines.h"
#include <filesystem>
#include <unistd.h>


int main(int argc, char** argv) {
    aiml::venv::enterOwnVenv();                              // spec/68 F68-185
    // `aiml package` (spec/68 §15) — packs a built project, builds nothing.
    if (argc > 1 && std::string(argv[1]) == "package") { return aiml::venv::packageCommand(argc - 2, &argv[2]); }
    // `aiml venv` (spec/68) — a subcommand, not an input file.
    if (argc > 1 && std::string(argv[1]) == "venv") { return aiml::venv::command(argc - 2, &argv[2]); }
    // `aiml build` (spec/68 §7) — builds an aiml project without exodus.
    if (argc > 1 && std::string(argv[1]) == "build") { return aiml::build::command(argc - 2, &argv[2]); }
    // `aiml --version` (spec/68 F68-117): the version the release was packaged as, read from
    // lib/aiml.version next to the runtime; a compiler from a build tree has none.
    if (argc == 2 && std::string(argv[1]) == "--version") {
        std::error_code ec;
        std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
        std::filesystem::path stamp = exe.parent_path().parent_path() / "lib" / "aiml.version";
        std::ifstream in(stamp);
        std::string v;
        bool have_version = false;
        if (!ec && in) { have_version = std::getline(in, v) && !v.empty(); }
        if (have_version) {
            while (!v.empty() && aiml::ascii_isspace(static_cast<unsigned char>(v.back())) != 0) { v.pop_back(); }
            std::cout << "aiml " << v << std::endl;
        } else {
            std::cout << "aiml (unreleased: no " << stamp.string() << ")" << std::endl;
        }
        return 0;
    }

    std::string inputFile;
    std::string outputFile;
    LogLevel logLevel = LogLevel::WARNING;

    bool runMode = false;
    bool emitMain = false;
    // spec/70 §11.3 — measurement switches.  They change nothing in the generated code.
    bool phaseTimes = false;   // F70-90: phase counters on stderr
    bool parseOnly = false;    // F70-91: stop after parse/AST
    bool noCacheFlag = false;  // F70-92: forbid __aiml_cache for this run
    bool reportPrefabs = false;
    bool checkOnly = false;   // --check: only check, report machine-readably (spec/49)
    // spec/73: code obfuscation switches.
    int32_t      obfuscateLevel   = 0;
    uint64_t obfuscateSeed    = 0;
    int32_t      obfuscateDensity = 2;
    std::string reportFilter;
    std::string targetTriple;
    std::string assetRoots;  // raw comma-separated string, parsed in compile()
    // spec/68 F68-196: per-unit builds.  --unit compiles one file as a library unit
    // (its imports read for their declarations, not compiled); --import-list=<file>
    // compiles the entry without its imports and lists them in <file>; --build-facts=<file>
    // runs the whole-build checks over the facts files <file> names.
    bool unitMode = false;
    std::string importListFile;
    std::string buildFactsList;

    // Program args: everything after '--' is forwarded to the AIML program
    int32_t programArgc = 0;
    char** programArgv = nullptr;

    // Simple arg parsing
    for (int32_t i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--") {
            // Everything after '--' becomes the AIML program's argv[1..]
            // We'll prepend argv[0] (inputFile) later
            programArgc = argc - i;  // includes slot for argv[0]
            programArgv = &argv[i];  // points at '--'; we'll fix up below
            break;
        } else if (arg == "--log-level" && i + 1 < argc) {
            std::string levelStr = argv[++i];
            if (levelStr == "DEBUG") { logLevel = LogLevel::DEBUG; }
            else if (levelStr == "INFO") { logLevel = LogLevel::INFO; }
            else if (levelStr == "WARN") { logLevel = LogLevel::WARNING; }
            else if (levelStr == "ERROR") { logLevel = LogLevel::ERROR; }
            else if (levelStr == "VERBOSE") { logLevel = LogLevel::VERBOSE; } else {
                // No other case.
            }
        } else if (arg == "-r" || arg == "--run") {
            runMode = true;
        } else if (arg == "--emit-main") {
            emitMain = true;
        } else if (arg == "--phase-times") {
            phaseTimes = true;
        } else if (arg == "--parse-only") {
            parseOnly = true;
        } else if (arg == "--no-cache") {
            noCacheFlag = true;
        } else if (arg == "--unit") {
            unitMode = true;
        } else if (arg.rfind("--import-list=", 0) == 0) {
            importListFile = arg.substr(aiml::rt::str_length("--import-list="));
        } else if (arg.rfind("--build-facts=", 0) == 0) {
            buildFactsList = arg.substr(aiml::rt::str_length("--build-facts="));
        } else if (arg == "--check") {
            checkOnly = true;
        } else if (arg == "--prefab-report") {
            reportPrefabs = true;
        } else if (arg.rfind("--prefab-report=", 0) == 0) {
            // --prefab-report=<scene> — focus on one scene: case-insensitive
            // substring matched against source path / owner class / action class.
            reportPrefabs = true;
            reportFilter = arg.substr(aiml::rt::str_length("--prefab-report="));
        } else if (arg == "--target" && i + 1 < argc) {
            ++i; targetTriple = argv[i];
            if (targetTriple == "wasm32") { targetTriple = "wasm32-unknown-emscripten"; }
        } else if (arg == "-o" && i + 1 < argc) {
            ++i; outputFile = argv[i];
        } else if (arg == "--define" || arg.rfind("--define=", 0) == 0) {
            // spec/72 F72-1: <name>=<JSON value>, as often as needed (the last one wins).
            std::string spec;
            if (arg == "--define") {
                if (i + 1 >= argc) { std::cerr << "--define wants <name>=<value>" << std::endl; return 1; }
                ++i; spec = argv[i];
            } else {
                spec = arg.substr(aiml::rt::str_length("--define="));
            }
            std::string err;
            if (!aiml::definesAdd(spec, err)) { std::cerr << err << std::endl; return 1; }
        } else if (arg == "--obfuscate" && i + 1 < argc) {
            // spec/73 F73-1: --obfuscate <0..2>.
            ++i; obfuscateLevel = std::atoi(argv[i]);
        } else if (arg == "--obfuscate-seed" && i + 1 < argc) {
            // spec/73 F73-4: hex seed for reproducible, diverse builds.
            ++i; obfuscateSeed = aiml::rt::text_to_ulong_long(argv[i], nullptr, 16);
        } else if (arg == "--obfuscate-density" && i + 1 < argc) {
            std::string d = argv[++i];
            obfuscateDensity = (d == "low") ? 1 : (d == "high") ? 3 : 2;  // default medium
        } else if (arg.rfind("--asset-roots=", 0) == 0) {
            // Asset Registry (spec/22, backlog 2026-06-07): scan these roots
            // (dirs or single files) at compile-start, register stems by kind.
            assetRoots = arg.substr(aiml::rt::str_length("--asset-roots="));
        } else if (arg[0] == '-') {
            std::cerr << "Unknown option: " << arg << std::endl;
            return 1;
        } else {
            if (!inputFile.empty()) {
                std::cerr << "Multiple input files specified: " << inputFile << " and " << arg << std::endl;
                return 1;
            }
            inputFile = arg;
        }
    }

    if (!buildFactsList.empty()) {
        // F68-196: the whole-build checks over the units' facts, in the order listed.
        Logger::instance().setLevel(logLevel);
        AIMLCompiler checker;
        std::ifstream list(buildFactsList);
        if (!list) { std::cerr << buildFactsList << ": cannot be read" << std::endl; return 1; }
        std::string line;
        while (std::getline(list, line)) {
            if (line.empty()) { continue; }
            std::string err;
            if (!checker.mergeBuildFacts(line, err)) { std::cerr << err << std::endl; return 1; }
        }
        checker.runWholeBuildChecks();
        return Logger::instance().hasErrors() ? 1 : 0;
    }

    if (inputFile.empty()) {
        std::cerr << "Usage: aiml <input.aiml> [-o output.o|output.ll] [--log-level DEBUG|INFO|WARN|ERROR] [-r]\n"
                     "       aiml <input.aiml> --check | --parse-only | --phase-times | --no-cache   (spec/70 §11.3)\n"
                     "       aiml <input.aiml> --define <name>=<JSON value> ...   (spec/72)\n"
                     "       aiml venv create <dir> [--runtime <libaiml.so>]\n"
                     "       aiml <input.aiml> -o <out.o|out.ll> --unit | --import-list=<file>   (spec/68 F68-196)\n"
                     "       aiml --build-facts=<file>   (spec/68 F68-196)\n"
                     "       aiml build [-c <config.json>]... [--all]" << std::endl;
        return 1;
    }

    // Default: no -o means JIT run (like python)
    if (outputFile.empty() && !runMode) {
        runMode = true;
    }

    if (outputFile.empty()) {
        size_t lastDot = inputFile.find_last_of(".");
        if (lastDot != std::string::npos) {
            outputFile = inputFile.substr(0, lastDot) + ".ll";
        } else {
            outputFile = inputFile + ".ll";
        }
    }

    Logger::instance().setLevel(logLevel);

    AIMLCompiler compiler;
    if (!targetTriple.empty()) { compiler.setTargetTriple(targetTriple); }
    if (!assetRoots.empty()) { compiler.setAssetRoots(assetRoots); }
    
    // The running binary itself, also when it was started via PATH (spec/68 F68-21).
    {
        std::error_code ec;
        std::filesystem::path self = std::filesystem::canonical("/proc/self/exe", ec);
        compiler.compilerPath = ec ? std::string(argc > 0 ? argv[0] : "") : self.string();
        LOG_DEBUG("Compiler Path: " + compiler.compilerPath);
    }

    // Check if output is object file
    LOG_DEBUG("inputFile=" + inputFile);
    LOG_DEBUG("outputFile=" + outputFile);
    LOG_DEBUG("runMode=" + std::to_string(runMode));
    
    bool isObjectFile = outputFile.length() >= 2 && outputFile.substr(outputFile.length() - 2) == ".o";
    LOG_DEBUG("isObjectFile=" + std::to_string(isObjectFile));

    compiler.phaseTimes = phaseTimes;
    compiler.parseOnly   = parseOnly;
    if (noCacheFlag) { compiler.noCache = true; }
    // spec/73: obfuscation forces --no-cache off? no — it joins the cache key
    // (F73-30) via definesKey below; here we just hand the options to the compiler.
    compiler.obfuscateLevel   = obfuscateLevel;
    compiler.obfuscateSeed    = obfuscateSeed;
    compiler.obfuscateDensity = obfuscateDensity;
    if (obfuscateLevel > 0) { compiler.noCache = true; }  // first cut: never serve a cached plain object for an obfuscated build (F73-30)

    // F68-196: a unit compiles no import; neither does an entry that lists its imports.
    if (unitMode || !importListFile.empty()) { compiler.importObjects = false; }
    if (unitMode) {
        compiler.libraryMode = true;
        compiler.reportUnreadDefines = false;
    }
    if (!importListFile.empty()) { compiler.deferWholeBuildChecks = true; }

    // The .d of an object (Makefile form): the source, every import it read, and the
    // assets scanned via --asset-roots (they are baked into the registry, so a changed
    // asset recompiles without --clean).
    auto writeDepFile = [&](const std::string& target, const std::string& depPath) {
        std::ofstream depOut(depPath);
        depOut << target << ": " << inputFile;
        for (const auto& src : compiler.importedSourceFiles) { depOut << " \\\n  " << src; }
        const auto& assetStores = AIML::AssetScanner::instance().all_stores();
        for (const auto& kv : assetStores) {
            for (const auto& se : kv.second) { depOut << " \\\n  " << se.second.abs_path; }
        }
        depOut << "\n";
    };
    // F68-196: what aiml build needs after the compile -- the unit's facts for the
    // whole-build checks, and for the entry the list of the imports to compile.
    auto writeUnitOutputs = [&](const std::string& target, size_t extLen) -> bool {
        const std::string stem = target.substr(0, target.size() - extLen);
        if (!compiler.writeBuildFacts(stem + ".facts")) {
            LOG_ERROR("cannot write " + stem + ".facts");
            return false;
        }
        if (!importListFile.empty()) {
            std::ofstream list(importListFile, std::ios::trunc);
            for (const auto& imp : compiler.unitImports) { list << imp << "\n"; }
            if (!list) {
                LOG_ERROR("cannot write " + importListFile);
                return false;
            }
        }
        return true;
    };

    if (unitMode) {
        const bool unitLL = outputFile.size() >= 3 && outputFile.compare(outputFile.size() - 3, 3, ".ll") == 0;
        const bool unitObj = outputFile.size() >= 2 && outputFile.compare(outputFile.size() - 2, 2, ".o") == 0;
        if (!unitLL && !unitObj) {
            std::cerr << "--unit wants -o <file>.o or -o <file>.ll" << std::endl;
            return 1;
        }
        compiler.noCache = true;
        compiler.emitImportsAsLL = unitLL;
        compiler.compile(inputFile, "/dev/null");
        if (Logger::instance().hasErrors()) {
            compiler.reportPhaseTimes();
            LOG_ERROR("Compilation failed with errors.");
            return 1;
        }
        // Written beside and renamed, as resolveImport publishes an import: a failed or
        // interrupted unit never leaves an object that looks complete.
        const std::string tmpPath = outputFile + ".tmp." + std::to_string(getpid());
        if (unitLL) { compiler.saveModule(tmpPath); }
        else { compiler.compileToObject(inputFile, tmpPath); }
        compiler.reportPhaseTimes();
        std::error_code ec;
        if (Logger::instance().hasErrors()) {
            std::filesystem::remove(tmpPath, ec);
            LOG_ERROR("Compilation failed with errors.");
            return 1;
        }
        if (!writeUnitOutputs(outputFile, unitLL ? 3 : 2)) { return 1; }
        writeDepFile(outputFile, outputFile.substr(0, outputFile.size() - (unitLL ? 3 : 2)) + ".d");
        std::filesystem::rename(tmpPath, outputFile, ec);
        if (ec) {
            std::filesystem::remove(tmpPath, ec);
            std::cerr << "cannot write " << outputFile << std::endl;
            return 1;
        }
        return 0;
    }

    if (parseOnly) {
        // --parse-only (spec/70 F70-91): only the front-end pass.  compile()
        // returns after the AST, so no file comes into being -- the -o target
        // is deliberately not touched.  The diagnostics of the pass
        // decide the return value, otherwise the switch would be a silent
        // shortcut around the checks.
        compiler.compile(inputFile, "/dev/null");
        compiler.reportPhaseTimes();
        return Logger::instance().hasErrors() ? 1 : 0;
    }

    if (checkOnly) {
        // --check (spec/49, cosmos spec/98 F98-8): only analyse, generate
        // nothing — the same construction as --prefab-report.  Output is
        // tab-separated, because messages contain colons and spaces
        // and a caller would otherwise have to guess again.
        // Human output muted: --check delivers EXCLUSIVELY the
        // tab-separated records, otherwise a caller has to filter again.
        Logger::instance().setCollect(true);
        Logger::instance().setSuppressed(true);
        compiler.noCache = true;
        compiler.compile(inputFile, "/dev/null");
        int32_t errs = 0;
        const auto& diagList = Logger::instance().diags();
        for (const auto& d : diagList) {
            std::string file = "-";
            std::string line = "0";
            std::string col = "0";
            std::string msg = d.text;
            // spec/49 F49-100/F49-101: the location comes FIRST and in exactly one
            // form, "<file>:<line>[:<column>]: ".  That is why it is read here
            // ANCHORED and not searched for in the text.
            //
            // Previously this reader searched for ".aiml:" ANYWHERE in the message and
            // guessed the boundaries via rfind(' ').  For a YAML syntax message
            // that contains the file name twice, the path thus ended up in the field
            // LINE — a record that no tool can read (measured
            // 2026-11-16).  What does not match exactly now stays text with
            // line 0: an admitted gap instead of a wrong statement.
            {
                size_t cut = msg.find(": ");
                // "<file>:<number>[:<number>]" before the ": " — everything else falls through
                while (cut != std::string::npos) {
                    const std::string head = msg.substr(0, cut);
                    size_t lastColon = head.rfind(':');
                    if (lastColon != std::string::npos && lastColon + 1 < head.size()) {
                        auto allDigits = [](const std::string& s) {
                            return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
                        };
                        const std::string tail = head.substr(lastColon + 1);
                        if (allDigits(tail)) {
                            const std::string rest = head.substr(0, lastColon);
                            size_t prevColon = rest.rfind(':');
                            if (prevColon != std::string::npos &&
                                allDigits(rest.substr(prevColon + 1))) {
                                file = rest.substr(0, prevColon);
                                line = rest.substr(prevColon + 1);
                                col  = tail;                 // datei:zeile:spalte
                            } else {
                                file = rest;
                                line = tail;                 // datei:zeile
                            }
                            msg = msg.substr(cut + 2);
                            break;
                        }
                    }
                    // No "file:line" -- but fmtLoc knows two further forms
                    // when no line is known: "file: " and
                    // "file (in function): ".  Both name the FILE, and it
                    // belongs in the field, even if the line stays 0 (F49-100:
                    // admitted gap instead of a guess).
                    const std::string inMark = " (in ";
                    size_t im = head.find(inMark);
                    std::string cand = (im == std::string::npos) ? head : head.substr(0, im);
                    if (cand.size() > 5 &&
                        cand.compare(cand.size() - 5, 5, ".aiml") == 0 &&
                        cand.find(' ') == std::string::npos) {
                        file = cand;
                        msg = msg.substr(cut + 2);
                        if (im != std::string::npos) {
                            // The function stays in the text -- it is part of the
                            // statement, not of the location (F49-102).
                            msg = head.substr(im + 1) + ": " + msg;
                        }
                    }
                    break;
                }
            }
            if (std::string(d.sev) == "error") { ++errs; }
            std::cout << d.sev << '\t' << file << '\t' << line << '\t' << col
                      << '\t' << d.origin << '\t' << msg << std::endl;
        }
        compiler.reportPhaseTimes();
        return errs > 0 ? 1 : 0;
    }

    if (reportPrefabs) {
        // --prefab-report: analysis-only.  Walk the whole import graph and print
        // a prefab wiring report; emit no objects/binary.  noCache forces every
        // import to be re-walked (a cache hit would skip a module's facts).
        compiler.reportPrefabsMode = true;
        compiler.prefabReportFilter = reportFilter;
        compiler.noCache = true;
        compiler.compile(inputFile, "/dev/null");
        return 0;
    }

    if (runMode) {
        // JIT Mode
        LOG_DEBUG("JIT Run Mode. Saving IR to " + outputFile);
        compiler.compile(inputFile, "/dev/null"); // Compile module
        compiler.reportPhaseTimes();

        if (Logger::instance().hasErrors()) {
            LOG_ERROR("Compilation failed with errors.");
            return 1;
        }

        compiler.generateEntryPoint();            // Add main wrapper
        if (programArgc > 0) {
            // Build proper argv: inputFile as argv[0], then post-'--' args
            std::vector<char*> progArgvVec;
            progArgvVec.push_back(const_cast<char*>(inputFile.c_str()));
            for (int32_t i = 1; i < programArgc; i++) {
                progArgvVec.push_back(programArgv[i]);
            }  // programArgv[0] was '--'
            progArgvVec.push_back(nullptr);
            return compiler.jitRun(static_cast<int>(progArgvVec.size()) - 1, progArgvVec.data());
        }
        return compiler.jitRun();
    } 
    
    // Determine Output Type
    bool isLL = outputFile.length() >= 3 && outputFile.substr(outputFile.length() - 3) == ".ll";
    bool isObj = outputFile.length() >= 2 && outputFile.substr(outputFile.length() - 2) == ".o";
    bool isExe = !isLL && !isObj;

    if (isLL) {
        LOG_DEBUG("Standard IR Compilation Mode");
        // When emitting text IR for an external toolchain, also have the
        // import resolver emit .ll side files (instead of .o) — exodus picks
        // them up automatically. Native object builds keep .o behavior.
        compiler.emitImportsAsLL = true;
        // Disable internal import cache — the build tool (exodus) handles
        // caching and expects side files next to the main output.
        compiler.noCache = true;
        compiler.outputDir = std::filesystem::path(outputFile).parent_path().string();
        // Compile and generate entry point for LL debugging
        compiler.compile(inputFile, outputFile); // Parse and populate module
        compiler.reportPhaseTimes();

        if (Logger::instance().hasErrors()) {
            LOG_ERROR("Compilation failed with errors.");
            return 1;
        }

        // --emit-main: add main entry point and re-emit IR text.
        // Required when the .ll is consumed standalone by another toolchain
        // (e.g. emcc → WASM) since emcc needs a main() to produce a runnable.
        if (emitMain) {
            compiler.generateEntryPoint();
            compiler.saveModule(outputFile);
        }
        // This writes file WITHOUT entry point wrapper (unless --emit-main).

        // Write .d depfile (same shape as the .o path uses) so a build tool can
        // tell when the object is out of date.
        writeDepFile(outputFile, outputFile.substr(0, outputFile.size() - 3) + ".d");
        if (!importListFile.empty() && !writeUnitOutputs(outputFile, 3)) { return 1; }
        
        // We can't easily print module from here without LLVM headers.
        // HACK: call compile again with empty file? No.
        // Better: compiler should have emitIR method?
        // OR: Since we exposed generateEntryPoint, we can't use compiler.compile(..., output) because it writes too early.
        // Let's assume user is okay with NO entry point in .ll if they didn't ask for executable?
        // But for debugging we want it.
        // Let's add 'saveIR' to compiler? 
        // For now: Just use valid output file in compile() for parsing, but that doesn't include entry point.
        
        // If users want to see wrapper, this is a limitation.
        // For 'test_namespace.aiml', we want to run it (-r). 
        // The -r path is above (runMode). 
        // The -o output.ll path is for inspection.
        
    } else {
        // Compile to Object (Intermediate or Final)
        std::string objFile = isExe ? outputFile + ".o" : outputFile;

        LOG_DEBUG("Compiling to Object: " + objFile);

        // Disable internal import cache — the build tool handles caching.
        compiler.noCache = true;
        // Store import .o files next to the main .o file.
        compiler.outputDir = std::filesystem::path(objFile).parent_path().string();

        // 1. Compile Module
        compiler.compile(inputFile, "/dev/null"); 
        
        if (Logger::instance().hasErrors()) {
            LOG_ERROR("Compilation failed with errors.");
            return 1;
        }
        
        // 2. Generate Entry Point — always for .o and .exe
        compiler.generateEntryPoint();
        
        // 3. Emit Object
        compiler.compileToObject(inputFile, objFile);
        compiler.reportPhaseTimes();
        
        // Linking
        if (isExe) {
            LOG_INFO("Linking executable: " + outputFile);
            std::string linkCmd = "clang -o \"" + outputFile + "\" \"" + objFile + "\"";
            
            // Link math library handling? (Standard C libs are linked by clang default)
            linkCmd += " -lm -lstdc++"; // Ensure stdlibs

            for (const auto& dep : compiler.linkedObjects) {
                linkCmd += " \"" + dep + "\"";
            }
            
            LOG_DEBUG("Link Command: " + linkCmd);
            int32_t ret = std::system(linkCmd.c_str());
            if (ret != 0) {
                LOG_ERROR("Linking failed.");
                return 1;
            }
            
            // Cleanup temp object
            if (isExe) {
                std::filesystem::remove(objFile);
            }
            
        } else {
             // Write standard .d dependency file (Makefile format) for build systems
             writeDepFile(objFile, objFile.substr(0, objFile.size() - 2) + ".d");
             if (!importListFile.empty() && !writeUnitOutputs(objFile, 2)) { return 1; }

             if (!compiler.linkedObjects.empty()) {
                 std::string linkMsg = "Compiled " + outputFile + ". Link with: ";
                 for (const auto& dep : compiler.linkedObjects) { linkMsg += dep + " "; }
                 LOG_INFO(linkMsg);
             }

             // Remove stale .deps sidecar (legacy format)
             std::filesystem::remove(objFile + ".deps");
        }
    }
    
    return 0;
}
